#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"
#include <cstdio>
#include <cstdlib>

namespace intermediate::proof {

// A summarized class prototype is a value tree, not region or symbol
// identity. Rebind every nested scalar leaf when constructing a fresh
// materialized element or replaying an isolated destructor. Non-null
// pointer authority, payloads, arrays and function values are not copied
// into a different object or proof state by this uniform range slice.
static std::optional<Value> rebind_class_prototype(State& state,const Value& source,usize depth=0) {
    if (depth>64 || source.function || source.payload || source.alternative || source.array_elements || source.integral_array_run ||
        source.type.reference_access ||
        (source.address.kind!=AddressKind::Unknown && source.address.kind!=AddressKind::Null)) return {};
    Value result;result.type=source.type;result.range=source.range;result.wide_range=source.wide_range;
    result.integer_bits=source.integer_bits;result.float_bits=source.float_bits;
    if (source.record_elements) {
        if (source.type.pointer_depth || source.address.kind!=AddressKind::Unknown) return {};
        result.record_elements=std::make_shared<std::map<usize,Value>>();
        for (const auto& [slot,member]:*source.record_elements) {
            auto rebound=rebind_class_prototype(state,member,depth+1);
            if (!rebound) return {};
            result.record_elements->emplace(slot,std::move(*rebound));
        }
    } else if (source.type.pointer_depth) {
        if (source.address.kind!=AddressKind::Null) return {};
        result.address.kind=AddressKind::Null;
    } else if (source.address.kind!=AddressKind::Unknown) return {};
    return state.remember(std::move(result));
}
bool Engine::class_tail_contains(const State& state,const Region& region,i64 offset) const {
    if (!region.class_tail || offset<0) return false;
    const auto& tail=*region.class_tail;
    const auto stride=size(tail.type);
    if (!stride || *stride<=0 || offset%*stride) return false;
    const auto index=offset / *stride;
    if (index<tail.first || index==std::numeric_limits<i64>::max()) return false;
    auto end=tail.end;
    if (tail.end_symbol) if (auto found=state.intervals.find(tail.end_symbol);found!=state.intervals.end()) end=found->second;
    if ((end.low_known && end.low>index) ||
        (tail.end_symbol && proven_integer_at_least(state,tail.end_symbol,index+1))) return true;
    const auto bound=affine_interval(state,tail.end,tail.end_symbol);
    return bound && affine_order(state,AffineBound{{},index},*bound,true);
}

Value Engine::materialize_class_tail(State& state,Id backing,i64 offset,Type pointer_type,SourceSpan span) {
    auto& root=state.regions.at(backing);
    if (!class_tail_contains(state,root,offset)) fail(span,"class element is outside its live summarized range");
    const auto& tail=*root.class_tail;
    auto found=root.object_regions.find(offset);
    Id element{};
    if (found!=root.object_regions.end()) {
        element=found->second;
        const auto& object=state.regions.at(element);
        if (object.alive!=Liveness::Live || !object.placement_object || object.backing!=backing ||
            object.backing_offset!=offset || object.parent || !same_object_type(object.object_type,tail.type) ||
            !root.objects.contains(offset) || !same_object_type(root.objects.at(offset),tail.type))
            fail(span,"class element has an invalidated or incompatible lifetime");
    } else {
        if (tail.opaque_input || (!tail.type.pointer_depth && !tail.prototype.record_elements))
            fail(span,"caller-owned occupied range requires the actual element state, not a default prototype");
        const auto stride=size(tail.type),alignment=native_alignment(tail.type);
        if (!stride || !alignment) fail(span,"summarized class has no native layout");
        Region object;
        object.kind=RegionKind::Stack;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
        object.owner_frame=root.owner_frame;object.backing=backing;object.backing_offset=offset;
        object.placement_object=true;object.object_type=tail.type;object.extent=Interval::constant(*stride);
        object.alignment=alignment;
        element=state.fresh();state.regions.emplace(element,std::move(object));
        root.objects.emplace(offset,tail.type);root.object_regions.emplace(offset,element);
        Value receiver;receiver.type=tail.type;++receiver.type.pointer_depth;receiver.type.set_mutable_pointee(true);
        receiver.address={AddressKind::Region,element,{0,0}};
        if (!same_object_type(tail.prototype.type,tail.type)) fail(span,"summarized class prototype has incompatible type");
        auto prototype=rebind_class_prototype(state,tail.prototype);
        if (!prototype) fail(span,"summarized class prototype has unsupported nested value or pointer authority");
        store(state,receiver,*prototype,tail.type,span);
    }
    Value result;result.type=pointer_type;result.address={AddressKind::Region,element,{0,0}};
    return state.remember(std::move(result));
}

// Check the actual constructor/destructor in an isolated proof state, not
// a synthesized zeroing rule. Nothing except its complete receiver and
// function-owned temporary storage can carry mutable data in this slice.
// Address-to-integer observation, globals, indirect calls and dynamic
// ownership cannot be generalized from one representative to every index.
std::optional<Value> Engine::uniform_class_probe(const Function* method,Type type,const Value* initial,SourceSpan span) {
    const auto* cls=program.find(type.class_type);
    const auto stride=size(type),alignment=native_alignment(type);
    const auto scalar_record_tree=[&](auto&& self,Type current,usize depth)->bool {
        if (depth>64 || current.reference_access) return false;
        if (scalar(current)) return true;
        const auto* nested=program.find(current.class_type);
        return nested && record(current) && std::all_of(nested->fields.begin(),nested->fields.end(),[&](const auto& field){return self(self,field.type,depth+1);});
    };
    if (!cls || !record(type) || !stride || *stride<=0 || !alignment || !scalar_record_tree(scalar_record_tree,type,0)) return {};
    if (method) {
        if (method->parameters.size()!=1 || builtin(method->return_type)!=K::kw_void ||
            method->external || method->blocks.empty()) return {};
        auto receiver_type=method->parameters.front().type;
        if (receiver_type.pointer_depth!=1) return {};
        receiver_type.remove_pointers();receiver_type.reference_access=0;
        if (!same_object_type(receiver_type,type)) return {};
        std::set<usize> visited;
        std::vector<const Function*> pending{method};
        while (!pending.empty()) {
            const auto& current=*pending.back();pending.pop_back();
            if (!visited.insert(current.id.index()).second) continue;
            if (visited.size()>128) return {};
            for (const auto& block:current.blocks) for (const auto& ins:block.instructions) {
                if (ins.kind==I::Kind::GlobalAddress || ins.kind==I::Kind::IndirectCall ||
                    ins.kind==I::Kind::FunctionAddress || ins.kind==I::Kind::VirtualFunctionAddress ||
                    ins.kind==I::Kind::RegisterDestruction || ins.kind==I::Kind::AbstractFieldRead ||
                    ins.kind==I::Kind::AbstractFieldWrite) return {};
                if (ins.kind==I::Kind::Conversion && bool(ins.type.pointer_depth)!=bool(ins.operand_type.pointer_depth))
                    return {};
                if (ins.kind==I::Kind::Binary && ins.operand_type.pointer_depth &&
                    ins.operation!=K::punc_equalequal && ins.operation!=K::punc_exclamationequal) return {};
                if (ins.kind==I::Kind::Call) {
                    const auto* callee=program.find(ins.callee);
                    if (!callee) return {};
                    pending.push_back(callee);
                }
            }
        }
    }
    State probe;probe.infer_requirements=false;
    const auto id=probe.fresh();
    Region object;object.kind=RegionKind::Stack;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
    object.object_type=type;object.extent=Interval::constant(*stride);object.alignment=alignment;
    probe.regions.emplace(id,std::move(object));
    Value receiver;receiver.type=type;++receiver.type.pointer_depth;receiver.type.set_mutable_pointee(true);
    receiver.address={AddressKind::Region,id,{0,0}};
    receiver=probe.remember(receiver);
    if (initial) {
        if (!initial->record_elements || !same_object_type(initial->type,type)) return {};
        auto value=rebind_class_prototype(probe,*initial);
        if (!value) return {};
        store(probe,receiver,*value,type,span);
    }
    if (method) {
        auto actual=receiver;actual.type=method->parameters.front().type;
        guard_native_stack(span);
        auto outcomes=invoke(*method,std::move(probe),{actual},0,span);
        if (outcomes.size()!=1 || outcomes.front().terminated) return {};
        probe=std::move(outcomes.front().state);
    }
    if (!probe.pending_relinquish.empty() || probe.has_children() || probe.child_first_id ||
        !probe.abstract_fields.empty() || !probe.global_slots.empty() || (probe.native_unknown_global_observer || probe.compact_array_unknown_observer || probe.native_abort_observer)) return {};
    const auto member_of_root=[&](Id region_id) {
        std::set<Id> visited;
        while (region_id && visited.insert(region_id).second && visited.size()<=64) {
            if (region_id==id) return true;
            const auto found=probe.regions.find(region_id);if (found==probe.regions.end()) break;
            region_id=found->second.parent;
        }
        return false;
    };
    for (const auto& [region_id,region]:probe.regions) {
        if (region.kind==RegionKind::Resource || region.kind==RegionKind::External || region.kind==RegionKind::Parameter ||
            region.kind==RegionKind::Global || region.declared_bytes || region.has_objects() || region.native_global_publication_blocked ||
            region.native_exposed || (region.alive==Liveness::Live && (region.backing || region.placement_object)) || region.foreign_consumed) return {};
        if (region.kind==RegionKind::Stack && region.alive==Liveness::Live && !member_of_root(region_id)) return {};
    }
    const auto complete_tree=[&](auto&& self,Id region_id,Type expected,usize depth)->bool {
        if (depth>64) return false;
        const auto& region=probe.regions.at(region_id);
        if (region.alive!=Liveness::Live || region.has_objects() || region.storage_ended || region.discarded_range || !same_object_type(region.object_type,expected)) return false;
        if (scalar(expected)) return region.fields.empty();
        const auto* nested=program.find(expected.class_type);
        if (!nested || !record(expected) || region.fields.size()!=nested->fields.size()) return false;
        for (usize slot=0;slot<nested->fields.size();++slot) {
            const auto child=region.fields.find(slot);
            if (child==region.fields.end() || probe.regions.at(child->second).parent!=region_id || !self(self,child->second,nested->fields[slot].type,depth+1)) return false;
        }
        return true;
    };
    if (!complete_tree(complete_tree,id,type,0)) return {};
    if (initial) return *initial; // actual destructor proved for every nested initialized leaf
    const auto value=load(probe,receiver,type,span);
    const auto exact_tree=[&](auto&& self,const Value& member,Type expected,usize depth)->std::optional<Value> {
        if (depth>64 || !same_object_type(member.type,expected) || member.function || member.payload || member.alternative || member.array_elements || member.integral_array_run) return {};
        Value exact;exact.type=expected;
        if (scalar(expected)) {
            exact.range=probe.interval(member);
            if (expected.pointer_depth) {
                if (member.address.kind!=AddressKind::Null) return {};
                exact.address.kind=AddressKind::Null;
            } else {
                if (member.address.kind!=AddressKind::Unknown || (!exact.range.exact() && !member.integer_bits && !member.float_bits)) return {};
                exact.integer_bits=member.integer_bits;exact.float_bits=member.float_bits;
            }
        } else {
            const auto* nested=program.find(expected.class_type);
            if (!nested || !record(expected) || !member.record_elements || member.record_elements->size()!=nested->fields.size()) return {};
            exact.record_elements=std::make_shared<std::map<usize,Value>>();
            for (usize slot=0;slot<nested->fields.size();++slot) {
                const auto found=member.record_elements->find(slot);
                if (found==member.record_elements->end()) return {};
                auto leaf=self(self,found->second,nested->fields[slot].type,depth+1);
                if (!leaf) return {};
                exact.record_elements->emplace(slot,std::move(*leaf));
            }
        }
        return exact;
    };
    return exact_tree(exact_tree,value,type,0);
}

// Verify actual ordinary destructor semantics on an unknown input
// object. Unknown members remain requirements, never a default prototype.
// Only receiver-local writes and discharging owned input resources can be
// generalized across a caller-owned range.
bool Engine::input_class_destructor_probe(const Function* method,Type type,SourceSpan span) {
    if (!method) return true;
    if (method->parameters.size()!=1 || method->external || method->blocks.empty() ||
        builtin(method->return_type)!=K::kw_void) return false;
    auto receiver_type=method->parameters.front().type;
    if (receiver_type.pointer_depth!=1) return false;
    receiver_type.remove_pointers();receiver_type.reference_access=0;
    if (!same_object_type(receiver_type,type)) return false;
    std::set<usize> visited;std::vector<const Function*> pending{method};
    while (!pending.empty()) {
        const auto* function=pending.back();pending.pop_back();
        if (!visited.insert(function->id.index()).second) continue;
        if (visited.size()>128) return false;
        for (const auto& block:function->blocks) for (const auto& ins:block.instructions) {
            if (ins.kind==I::Kind::GlobalAddress || ins.kind==I::Kind::IndirectCall ||
                ins.kind==I::Kind::FunctionAddress || ins.kind==I::Kind::VirtualFunctionAddress ||
                ins.kind==I::Kind::RegisterDestruction) return false;
            if (ins.kind==I::Kind::Call) {
                const auto* callee=program.find(ins.callee);
                if (!callee) return false;
                pending.push_back(callee);
            }
        }
    }
    State symbolic;symbolic.infer_requirements=true;
    auto receiver=symbolic_input(symbolic,method->parameters.front().type,0,"",span);
    if (receiver.address.kind!=AddressKind::Region) return false;
    const auto root=receiver.address.region;
    guard_native_stack(span);
    auto outcomes=invoke(*method,std::move(symbolic),{receiver},0,span);
    if (outcomes.empty()) return false;
    for (const auto& outcome:outcomes) {
        const auto& path=outcome.state;
        if (outcome.terminated || path.has_children() || path.child_first_id ||
            !path.pending_relinquish.empty() || !path.global_slots.empty() || !path.abstract_fields.empty() ||
            !path.native_scalar_resources.empty() || !path.borrowed_native_regions.empty() ||
            (path.native_unknown_global_observer || path.compact_array_unknown_observer || path.native_abort_observer))
            return false;
        const auto receiver_member=[&](Id id) {
            for (usize depth=0;id && depth<64;++depth) {
                if (id==root) return true;
                id=path.regions.at(id).parent;
            }
            return false;
        };
        for (const auto& [id,region]:path.regions) {
            if (region.kind==RegionKind::Global || region.kind==RegionKind::External ||
                region.native_global_publication_blocked) return false;
            if (region.kind==RegionKind::Resource && region.alive==Liveness::Live) return false;
            if (region.kind==RegionKind::Parameter && !receiver_member(id)) {
                if (region.alive==Liveness::Dead) {
                    if (region.family.empty()) return false;
                } else if (!region.cells.empty() || !region.symbolic_cells.empty() ||
                    region.declared_bytes || region.has_objects() || region.foreign_consumed ||
                    (region.native_exposed && region.nullness!=Nullness::Null))
                    return false;
            }
        }
    }
    return true;
}

// A narrow induction over a complete, straight-line placement/destruction
// iteration. The actual native loop remains untouched; proof metadata
// compresses only identical default class states and their lifetime debt.
// Descending scalar lifetime induction. Only the exact generated
// terminal-element retirement is summarized; no destructor calls, value
// reads from the retired backing, or unrelated writes are admitted.
// Checked affine traversal of a local scalar array. This is a true
// two-counter induction, not execution of every concrete iteration.
bool Engine::summarize_affine_indexed_array_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id) {
    const auto header=block_id;
    const auto* filter=std::getenv("CRUCIBLE_PROOF_AFFINE_ARRAY_TRACE");
    const auto name=identifiers.find(fn.name);
    const bool trace=filter && *filter && name.find(filter)!=std::string_view::npos;
    const auto reject=[&](int line) {
        if (trace) std::fprintf(stderr,"PROOF_AFFINE_ARRAY_TRACE function=%.*s header=%zu line=%d\n",
            static_cast<int>(name.size()),name.data(),header.index(),line);
        return false;
    };
    if (state.infer_requirements || state.compact_array_unknown_observer || state.has_children() || state.child_first_id || state.child_context ||
        receiver_trace || retry_trace || fn.abstract_contract || !state.pending_relinquish.empty() ||
        !state.mutexes.empty() || !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() ||
        !state.native_window_classes.empty() || !state.abstract_fields.empty() || !state.abstract_distinct.empty())
        return reject(__LINE__);
    const auto& head=fn.blocks.at(header.index());
    if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return reject(__LINE__);
    const auto& cmp=head.instructions.back();
    if (cmp.kind!=I::Kind::Binary || cmp.operation!=K::punc_lchevron || cmp.arguments.size()!=2 ||
        cmp.result!=head.terminator.condition) return reject(__LINE__);
    const auto body_id=head.terminator.target,exit=head.terminator.alternate_target;
    if (!body_id || body_id==header || !exit || exit==header || exit==body_id) return reject(__LINE__);
    const auto& body=fn.blocks.at(body_id.index());
    if (body.terminator.kind!=Term::Kind::Branch || body.terminator.target!=header) return reject(__LINE__);
    std::map<usize,const I*> definitions;
    usize stores=0,offsets=0,binaries=0;
    for (const auto& ins:body.instructions) {
        if (ins.result) definitions.emplace(ins.result.index(),&ins);
        switch (ins.kind) {
        case I::Kind::Store:++stores;break;
        case I::Kind::PointerOffset:++offsets;break;
        case I::Kind::Binary:++binaries;break;
        case I::Kind::Load:case I::Kind::Integer:case I::Kind::Conversion:break;
        default:return reject(__LINE__);
        }
    }
    if (trace) for (usize pos=0;pos<body.instructions.size();++pos) {
        const auto& ins=body.instructions[pos];
        std::fprintf(stderr,"PROOF_AFFINE_ARRAY_TRACE ir pos=%zu kind=%d op=%d type=%d ptr=%u result=%zu args=",pos,
            static_cast<int>(ins.kind),static_cast<int>(ins.operation),static_cast<int>(builtin(ins.type)),
            static_cast<unsigned>(ins.type.pointer_depth),ins.result?ins.result.index():0);
        for (auto arg:ins.arguments) std::fprintf(stderr,"%zu,",arg?arg.index():0);
        std::fprintf(stderr,"\n");
    }
    if (stores!=3 || offsets!=1 || binaries!=2) return reject(__LINE__);
    const auto body_value=[&](intermediate::Value::ID id){return id && definitions.contains(id.index());};
    for (const auto& block:fn.blocks) if (block.id!=body_id) {
        if (block.id!=header && ((block.terminator.kind==Term::Kind::Branch || block.terminator.kind==Term::Kind::ConditionalBranch) &&
            (block.terminator.target==body_id || block.terminator.alternate_target==body_id))) return reject(__LINE__);
        if (body_value(block.terminator.condition) || body_value(block.terminator.value)) return reject(__LINE__);
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return reject(__LINE__);
    }
    for (const auto& event:fn.lifetime_transitions)
        if (event.block==header || event.block==body_id || body_value(event.address) || body_value(event.count))
            return reject(__LINE__);
    for (const auto& event:fn.lifetime_ends)
        if (event.block==header || event.block==body_id || body_value(event.address) || body_value(event.relocation_destination)) return reject(__LINE__);
    const auto integral=[&](Type type) {
        return !type.pointer_depth && !type.reference_access && integer_width(builtin(type),program.target_layout.pointer_size) &&
            !wide_integer(builtin(type),program.target_layout.pointer_size) && builtin(type)!=K::kw_bool;
    };
    const auto exact_base=[](const Address& address) {
        return address.kind==AddressKind::Region && !address.sum_member && !address.offset_symbol &&
            address.offset.exact() && address.offset.low==0 && !address.scalar_lifetime && !address.prefix_origin;
    };
    const auto local=[&](const State& path,Id id) {
        const auto found=path.regions.find(id);
        if (found==path.regions.end()) return false;
        const auto& r=found->second;
        return r.kind==RegionKind::Stack && r.alive==Liveness::Live && r.nullness==Nullness::NonNull &&
            r.owner_frame==frame.id && r.storage_frame==frame.id && !r.parent && !r.backing &&
            !r.placement_object && !r.occupant && !r.storage_ended && !r.read_only &&
            !r.declared_bytes && !r.discarded_range && !r.foreign_consumed && !r.native_exposed &&
            !r.native_global_publication_blocked && !r.compact_array_blocked && !r.native_entry_argv_invalidated && !r.native_entry_argv_count &&
            !r.native_entry_string_source && !r.native_opaque && !r.native_module_lease &&
            !r.borrowed_value && !r.parameter && !r.has_objects() && r.fields.empty() &&
            r.object_regions.empty() && r.ended_objects.empty() && r.scalar_lifetimes.empty() &&
            !r.typed_prefix && !r.retired_typed_prefix && r.retired_prefixes.empty() &&
            !r.initialization_forgotten && r.possible_releases.empty();
    };
    const I* rank_load{};
    for (const auto& ins:head.instructions) if (ins.kind==I::Kind::Load && ins.result==cmp.arguments[0]) rank_load=&ins;
    if (!rank_load || rank_load->arguments.size()!=1 || !rank_load->arguments.front() ||
        !frame.values.contains(rank_load->arguments.front().index()) || !integral(rank_load->type)) return reject(__LINE__);
    const auto rank_address=lookup(frame,rank_load->arguments.front());
    if (!exact_base(rank_address.address) || !local(state,rank_address.address.region)) return reject(__LINE__);
    const auto rank_id=rank_address.address.region;
    Value reverse_address;
    // The only non-indexed stores are the two actual local counters.
    // Identify their stable storage, not a symbol with the same value.
    for (const auto& ins:body.instructions) if (ins.kind==I::Kind::Store && ins.arguments.size()==2 &&
        !body_value(ins.arguments[0])) {
        if (!ins.arguments[0] || !frame.values.contains(ins.arguments[0].index())) return reject(__LINE__);
        const auto pointer=lookup(frame,ins.arguments[0]);
        if (!exact_base(pointer.address) || !local(state,pointer.address.region)) return reject(__LINE__);
        if (pointer.address.region!=rank_id) {
            if (reverse_address.address.kind!=AddressKind::Unknown) return reject(__LINE__);
            reverse_address=pointer;
        }
    }
    if (!exact_base(reverse_address.address) || reverse_address.address.region==rank_id) return reject(__LINE__);
    const auto reverse_id=reverse_address.address.region;
    const auto& rslot=state.regions.at(rank_id);const auto& jslot=state.regions.at(reverse_id);
    const auto scalar_slot=[&](const Region& slot) {
        return integral(slot.object_type) && slot.cells.size()==1 && slot.cells.contains(0) &&
            same_object_type(slot.cells.at(0).type,slot.object_type) &&
            slot.symbolic_cells.empty() && slot.initialized_ranges.empty();
    };
    if (!scalar_slot(rslot) || !scalar_slot(jslot)) return reject(__LINE__);
    const auto rtype=rslot.object_type,jtype=jslot.object_type;
    if (!same_object_type(rtype,rank_load->type)) return reject(__LINE__);
    State incoming=state;Frame values=frame;
    const auto run_head=[&](State& path,Frame& environment) {
        for (const auto& ins:head.instructions) {
            if (&ins!=rank_load && &ins!=&cmp && ins.kind!=I::Kind::Integer) return false;
            instruction(fn,ins,path,environment);
        }
        return true;
    };
    try { if (!run_head(incoming,values)) return reject(__LINE__); }
    catch (const Failure&) { return reject(__LINE__); }
    const auto rank_start=incoming.interval(lookup(values,cmp.arguments[0]));
    const auto bound=incoming.interval(lookup(values,cmp.arguments[1]));
    const auto reverse_start=incoming.interval(incoming.regions.at(reverse_id).cells.at(0).value);
    if (!rank_start.exact() || !bound.exact() || !reverse_start.exact() || rank_start.low<0 ||
        bound.low<=rank_start.low || reverse_start.low<0 ||
        !same_object_type(lookup(values,cmp.arguments[1]).type,rtype) ||
        !incoming.interval(lookup(values,head.terminator.condition)).exact() ||
        !incoming.interval(lookup(values,head.terminator.condition)).low) return reject(__LINE__);
    const auto count=bound.low-rank_start.low;
    Id array_id{};Type element_type{};i64 stride{},reverse_step{},array_count{};
    const I* array_store{};
    const auto same_value=[&](const State& path,const Value& x,const Value& y) {
        const auto a=affine_value(path,x),b=affine_value(path,y);
        return a && b && affine_equal(path,*a,*b);
    };
    // Execute the actual source iteration. First identify precise wiring
    // from a real concrete base, then check it again on a universal
    // enclosing interval (all relevant arithmetic and memory operations).
    const auto run_body=[&](State& path,Frame& environment,bool identify) {
        for (const auto& [id,definition]:definitions) environment.values.erase(id);
        const auto r=path.regions.at(rank_id).cells.at(0).value;
        const auto j=path.regions.at(reverse_id).cells.at(0).value;
        const I* inc{};const I* dec{};const I* indexed{};
        Value next_r,next_j,element;
        bool wrote_r=false,wrote_j=false,wrote_array=false;
        for (const auto& ins:body.instructions) {
            for (auto argument:ins.arguments) if (!argument || !environment.values.contains(argument.index())) return reject(__LINE__);
            switch (ins.kind) {
            case I::Kind::Integer:instruction(fn,ins,path,environment);break;
            case I::Kind::Load: {
                if (ins.arguments.size()!=1) return reject(__LINE__);
                const auto pointer=lookup(environment,ins.arguments.front());
                if (!exact_base(pointer.address) ||
                    (pointer.address.region!=rank_id && pointer.address.region!=reverse_id)) return reject(__LINE__);
                instruction(fn,ins,path,environment);break;
            }
            case I::Kind::Conversion: {
                if (ins.arguments.size()!=1) return reject(__LINE__);
                const auto before=lookup(environment,ins.arguments.front());
                // Never convert a pointer into integer bits or otherwise
                // lose provenance. Array decay/qualification is checked by
                // the ordinary instruction, and must preserve the identity.
                if (bool(before.type.pointer_depth)!=bool(ins.type.pointer_depth)) return reject(__LINE__);
                if (!before.type.pointer_depth && (!integral(before.type) || !integral(ins.type))) return reject(__LINE__);
                instruction(fn,ins,path,environment);
                const auto after=lookup(environment,ins.result);
                if (before.type.pointer_depth) {
                    if (!exact_base(before.address) || !exact_base(after.address) ||
                        before.address.region!=after.address.region) return reject(__LINE__);
                } else if (!same_value(path,before,after)) return reject(__LINE__);
                break;
            }
            case I::Kind::Binary: {
                if (ins.arguments.size()!=2) return reject(__LINE__);
                const auto right_def=definitions.find(ins.arguments[1].index());
                if (right_def==definitions.end() || right_def->second->kind!=I::Kind::Integer) return reject(__LINE__);
                const auto left=lookup(environment,ins.arguments[0]);
                const auto right_value=lookup(environment,ins.arguments[1]);
                const auto right=path.interval(right_value);
                if (!right.exact() || right.low<=0) return reject(__LINE__);
                if (!inc && ins.operation==K::punc_plus && right.low==1 &&
                    same_object_type(ins.type,rtype) && same_object_type(ins.operand_type,rtype) &&
                    same_object_type(left.type,rtype) && same_object_type(right_value.type,rtype) &&
                    left.symbol && left.symbol==r.symbol) {
                    inc=&ins;instruction(fn,ins,path,environment);next_r=lookup(environment,ins.result);
                } else if (!dec && ins.operation==K::punc_minus && same_object_type(ins.type,jtype) &&
                    same_object_type(ins.operand_type,jtype) && same_object_type(left.type,jtype) &&
                    same_object_type(right_value.type,jtype) && left.symbol && left.symbol==j.symbol && (identify || right.low==reverse_step)) {
                    dec=&ins;if (identify) reverse_step=right.low;
                    instruction(fn,ins,path,environment);next_j=lookup(environment,ins.result);
                } else return reject(__LINE__);
                break;
            }
            case I::Kind::PointerOffset: {
                if (indexed || ins.arguments.size()!=2 || ins.operation==K::punc_minus) return reject(__LINE__);
                const auto base=lookup(environment,ins.arguments[0]),index=lookup(environment,ins.arguments[1]);
                if (!exact_base(base.address) || !same_value(path,index,j) || !local(path,base.address.region) ||
                    base.address.region==rank_id || base.address.region==reverse_id) return reject(__LINE__);
                const auto& storage=path.regions.at(base.address.region);
                const auto* cls=program.find(storage.object_type.class_type);
                const auto width=size(ins.operand_type);
                if (!cls || !cls->array_element.class_type || storage.object_type.pointer_depth ||
                    !integral(ins.operand_type) || !same_object_type(cls->array_element,ins.operand_type) ||
                    !same_object_type(ins.operand_type,rtype) || !width || *width<=0 ||
                    cls->array_count>static_cast<usize>(std::numeric_limits<i64>::max()) ||
                    !storage.extent.exact() || !multiply_nonnegative(static_cast<i64>(cls->array_count),*width) ||
                    storage.extent.low!=*multiply_nonnegative(static_cast<i64>(cls->array_count),*width)) return reject(__LINE__);
                if (identify) {array_id=base.address.region;element_type=ins.operand_type;
                    stride=*width;array_count=static_cast<i64>(cls->array_count);}
                else if (array_id!=base.address.region || !same_object_type(element_type,ins.operand_type) ||
                    stride!=*width || array_count!=static_cast<i64>(cls->array_count)) return reject(__LINE__);
                indexed=&ins;instruction(fn,ins,path,environment);element=lookup(environment,ins.result);
                if (element.address.kind!=AddressKind::Region || element.address.region!=array_id ||
                    element.address.sum_member || element.address.scalar_lifetime || element.address.prefix_origin) return reject(__LINE__);
                const auto actual=typed_prefix_index(path,element.address,stride),expected=affine_value(path,j);
                if (!actual || !expected || !affine_equal(path,*actual,*expected)) return reject(__LINE__);
                break;
            }
            case I::Kind::Store: {
                if (ins.arguments.size()!=2) return reject(__LINE__);
                const auto target=lookup(environment,ins.arguments[0]),value=lookup(environment,ins.arguments[1]);
                if (exact_base(target.address) && target.address.region==rank_id) {
                    if (wrote_r || !inc || ins.arguments[1]!=inc->result || !same_object_type(ins.type,rtype)) return reject(__LINE__);
                    wrote_r=true;
                } else if (exact_base(target.address) && target.address.region==reverse_id) {
                    if (wrote_j || !dec || ins.arguments[1]!=dec->result || !same_object_type(ins.type,jtype)) return reject(__LINE__);
                    wrote_j=true;
                } else {
                    if (wrote_array || !indexed || ins.arguments[0]!=indexed->result ||
                        !same_object_type(ins.type,element_type) || !same_value(path,value,r) ||
                        (identify?false:array_store!=&ins)) return reject(__LINE__);
                    wrote_array=true;if (identify) array_store=&ins;
                }
                instruction(fn,ins,path,environment);break;
            }
            default:return reject(__LINE__);
            }
        }
        if (!wrote_r || !wrote_j || !wrote_array || !inc || !dec || !indexed ||
            path.regions.at(rank_id).cells.at(0).value.symbol!=next_r.symbol ||
            path.regions.at(reverse_id).cells.at(0).value.symbol!=next_j.symbol) return reject(__LINE__);
        // The general arithmetic domain intentionally attaches affine
        // origin only to checked unsigned operations. Signed operations
        // were just checked on their entire typed enclosing interval;
        // their exact opcode, old input symbol, literal and stored result
        // identity establish the translation, without inventing a global
        // numeric_origin. Require the actual output interval to equal
        // that mathematical translation (and independently retain the
        // ordinary unsigned relational witness).
        const auto translated=[&](const Value& old,const Value& updated,i64 delta,Type type) {
            if (signed_integer_kind(builtin(type))) {
                const auto x=path.interval(old),y=path.interval(updated);
                const auto low=x.bounded()?add(x.low,delta):std::optional<i64>{};
                const auto high=x.bounded()?add(x.high,delta):std::optional<i64>{};
                return low && high && y==Interval{*low,*high} &&
                    within_math(MathRange{math_integer(*low),math_integer(*high)},
                        integer_domain(builtin(type),integer_width(builtin(type),program.target_layout.pointer_size)));
            }
            const auto prior=affine_value(path,old),actual=affine_value(path,updated);
            const auto expected=prior?affine_add(*prior,AffineBound{{},delta}):std::optional<AffineBound>{};
            return actual && expected && affine_equal(path,*actual,*expected);
        };
        if (!translated(r,next_r,1,rtype) || !translated(j,next_j,-reverse_step,jtype))
            return reject(__LINE__);
        return true;
    };
    State first=incoming;Frame first_frame=values;
    try { if (!run_body(first,first_frame,true)) return reject(__LINE__); }
    catch (const Failure& error) {
        if (trace) std::fprintf(stderr,"PROOF_AFFINE_ARRAY_TRACE first=%s\n",error.error.message().c_str());
        return reject(__LINE__); // ordinary base path will report a real first-step failure
    }
    if (!array_id || !array_store || reverse_step<=0 || stride<=0 || array_count<=0) return reject(__LINE__);
    const auto walked=multiply_nonnegative(count-1,reverse_step),finished=multiply_nonnegative(count,reverse_step);
    const auto last=walked?add(reverse_start.low,-*walked):std::optional<i64>{};
    const auto final_j=finished?add(reverse_start.low,-*finished):std::optional<i64>{};
    if (!last || !final_j ||
        !within_math(MathRange{math_integer(rank_start.low),math_integer(bound.low)},
            integer_domain(builtin(rtype),integer_width(builtin(rtype),program.target_layout.pointer_size))) ||
        !within_math(MathRange{math_integer(*final_j),math_integer(reverse_start.low)},
            integer_domain(builtin(jtype),integer_width(builtin(jtype),program.target_layout.pointer_size)))) return reject(__LINE__);
    const auto& destination=incoming.regions.at(array_id);
    // No implicit subobject/native/foreign alias can be erased by the
    // mathematical closed form. Scalar direct array storage only.
    for (const auto& [id,region]:incoming.regions) if (id!=array_id && region.alive!=Liveness::Dead) {
        if (region.parent==array_id || region.backing==array_id || region.parent==rank_id ||
            region.backing==rank_id || region.parent==reverse_id || region.backing==reverse_id) return reject(__LINE__);
        if ((region.kind==RegionKind::Parameter || region.kind==RegionKind::External) &&
            (!region.cells.empty() || !region.symbolic_cells.empty() || region.has_objects() ||
                region.initialized_all || !region.initialized_ranges.empty())) return reject(__LINE__);
    }
    for (const auto& [offset,cell]:destination.cells) {
        if (offset==0 && cell.value.integral_array_run && compact_integral_array(incoming,destination)) continue;
        if (offset<0 || offset%stride || offset/stride>=array_count || !same_object_type(cell.type,element_type))
            return reject(__LINE__);
    }
    const auto counters=[&](State& path,Interval i,Interval j) {
        Value rv;rv.type=rtype;rv.range=i;
        Value jv;jv.type=jtype;jv.range=j;
        path.regions.at(rank_id).cells.at(0).value=path.remember(rv);
        path.regions.at(reverse_id).cells.at(0).value=path.remember(jv);
        path.integer_expression_values.clear();path.integer_expression_correlation_disabled=true;
    };
    // Prove all operations over the actual preceding valid traversal
    // slice before accepting a closed form or replaying a counterexample.
    // The independently widened intervals cover every correlated pair;
    // no actual prefix body is skipped on the authority of a single base.
    const auto checked_prefix=[&](i64 n) {
        if (n<=0 || n>count) return false;
        const auto displacement=multiply_nonnegative(n-1,reverse_step);
        const auto bottom=displacement?add(reverse_start.low,-*displacement):std::optional<i64>{};
        const auto top_rank=add(rank_start.low,n-1);
        if (!bottom || !top_rank || *bottom<0) return false;
        State induction=incoming;Frame iteration=values;
        counters(induction,{rank_start.low,*top_rank},{*bottom,reverse_start.low});
        try {
            if (!run_head(induction,iteration)) return reject(__LINE__);
            if (!assume(induction,lookup(iteration,head.terminator.condition),true,head.terminator.span))
                return reject(__LINE__);
            return run_body(induction,iteration,false);
        } catch (const Failure& error) {
            if (trace) std::fprintf(stderr,"PROOF_AFFINE_ARRAY_TRACE widened=%s\n",error.error.message().c_str());
            return false;
        }
    };
    // A mathematically derived concrete first out-of-bounds iteration
    // is reachable after the checked unit-rank/constant-index recurrence.
    // The body has no array reads, calls or additional effects; replay
    // this actual witness rather than emit a convergence diagnostic.
    if (*last<0 || reverse_start.low>=array_count) {
        if (*last>=0 || reverse_start.low>=array_count) return reject(__LINE__);
        const auto witness=reverse_start.low/reverse_step+1;
        const auto displacement=multiply_nonnegative(witness,reverse_step);
        if (!displacement || witness>=count || !checked_prefix(witness)) return reject(__LINE__);
        const auto index=add(reverse_start.low,-*displacement);
        const auto rank=add(rank_start.low,witness);
        if (!index || !rank || *index>=0) return reject(__LINE__);
        State bad=incoming;Frame bad_frame=values;
        counters(bad,Interval::constant(*rank),Interval::constant(*index));
        if (!run_head(bad,bad_frame) || !assume(bad,lookup(bad_frame,head.terminator.condition),true,head.terminator.span))
            return reject(__LINE__);
        // Actual ordinary offset/store must reject the reachable witness.
        // Never accept the loop if the expected witness did not fail.
        (void)run_body(bad,bad_frame,false);
        return reject(__LINE__);
    }
    // Universal checked step. i and j may independently range across
    // their enclosing intervals; this only strengthens all arithmetic,
    // lifetime, alignment and bounds checks. Their exact relation follows
    // from the separately checked affine recurrences, not range guessing.
    if (!checked_prefix(count)) return reject(__LINE__);
    // Induction theorem: t in [0,count), i=i0+t, j=j0-step*t.
    // Every actual step writes precisely value i into the distinct slot j.
    // A complete initialized array can retain this as a single immutable
    // typed value cell, not thousands of independent materialized facts.
    auto& result=incoming.regions.at(array_id);
    if (const auto marker=result.cells.find(0);marker!=result.cells.end() && marker->second.value.integral_array_run)
        result.cells.erase(marker);
    result.symbolic_cells.clear();
    const auto in_written=[&](i64 byte) {
        const auto index=byte/stride;
        return index>=*last && index<=reverse_start.low && (reverse_start.low-index)%reverse_step==0;
    };
    for (auto at=result.cells.begin();at!=result.cells.end();)
        if (in_written(at->first)) at=result.cells.erase(at);else ++at;
    const auto retain=[&](i64 t) {
        const auto delta=multiply_nonnegative(t,reverse_step);
        const auto index=delta?add(reverse_start.low,-*delta):std::optional<i64>{};
        const auto position=index?multiply_nonnegative(*index,stride):std::optional<i64>{};
        const auto number=add(rank_start.low,t);
        if (!position || !number) return false;
        Value value;value.type=element_type;value.range=Interval::constant(*number);
        result.cells.insert_or_assign(*position,Cell{element_type,incoming.remember(value)});
        return true;
    };
    if (reverse_step==1) {
        const auto start=multiply_nonnegative(*last,stride),bytes=multiply_nonnegative(count,stride);
        if (!start || !bytes) return reject(__LINE__);
        if (*last==0 && reverse_start.low==array_count-1) result.initialized_all=true;
        else result.initialized_ranges.push_back({*start,Interval::constant(*bytes),0});
    }
    const Value::IntegralArrayRun relation{reverse_start.low,reverse_step,count,rank_start.low,1};
    if (result.initialized_all && compact_integral_array_storage(incoming,result) && result.cells.empty() &&
        valid_integral_array_run(result.object_type,relation)) {
        Value compact;compact.type=result.object_type;compact.array_initialized=true;
        compact.integral_array_run=relation;
        result.cells.emplace(0,Cell{compact.type,incoming.remember(std::move(compact))});
    } else if (count<=4096) {
        for (i64 t=0;t<count;++t) {budget(array_store->span);if (!retain(t)) return reject(__LINE__);}
    } else if (!retain(0) || !retain(count-1)) return reject(__LINE__);
    Value final_r;final_r.type=rtype;final_r.range=Interval::constant(bound.low);
    Value final_reverse;final_reverse.type=jtype;final_reverse.range=Interval::constant(*final_j);
    store(incoming,rank_address,incoming.remember(final_r),rtype,head.terminator.span);
    store(incoming,reverse_address,incoming.remember(final_reverse),jtype,head.terminator.span);
    for (const auto& [id,definition]:definitions) values.values.erase(id);
    if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
        return reject(__LINE__);
    incoming.effects.push_back("prove affine reverse indexed scalar array writes by checked two-counter induction");
    if (trace) std::fprintf(stderr,"PROOF_AFFINE_ARRAY_TRACE proved=%lld\n",static_cast<long long>(count));
    state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
}

bool Engine::summarize_integral_suffix_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id,std::vector<LoopExit>& alternatives) {
    using End=Function::LifetimeEnd::Kind;
    const auto header=block_id;
    const auto* filter=std::getenv("CRUCIBLE_PROOF_SUFFIX_TRACE");
    const auto name=identifiers.find(fn.name);
    const bool trace=filter && *filter && name.find(filter)!=std::string_view::npos;
    const auto reject=[&](int line) {
        if (trace) std::fprintf(stderr,"PROOF_SUFFIX_TRACE function=%.*s header=%zu line=%d\n",
            static_cast<int>(name.size()),name.data(),header.index(),line);
        return false;
    };
    if (state.has_children() || state.child_first_id || state.child_context || !state.pending_relinquish.empty() ||
        !state.mutexes.empty() || !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() ||
        !state.native_thread_observations.empty() || !state.abstract_fields.empty() || !state.abstract_distinct.empty())
        return reject(__LINE__);
    const auto& head=fn.blocks.at(header.index());
    if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return reject(__LINE__);
    const auto& cmp=head.instructions.back();
    const bool begin=cmp.operation==K::punc_lchevron;
    if (cmp.kind!=I::Kind::Binary || (!begin && cmp.operation!=K::punc_rchevron) ||
        cmp.result!=head.terminator.condition || cmp.arguments.size()!=2) return reject(__LINE__);
    const auto body_id=head.terminator.target,exit=head.terminator.alternate_target;
    if (!body_id || body_id==header || !exit || exit==header || body_id==exit) return reject(__LINE__);
    const auto& body=fn.blocks.at(body_id.index());
    if (body.terminator.kind!=Term::Kind::Branch || body.terminator.target!=header) return reject(__LINE__);
    std::map<usize,const I*> body_defs,head_defs;
    for (const auto& ins:body.instructions) if (ins.result) body_defs.emplace(ins.result.index(),&ins);
    for (const auto& ins:head.instructions) if (ins.result) head_defs.emplace(ins.result.index(),&ins);
    const auto body_value=[&](intermediate::Value::ID id){return id && body_defs.contains(id.index());};
    for (const auto& block:fn.blocks) if (block.id!=body_id) {
        if (block.id!=header && ((block.terminator.kind==Term::Kind::Branch || block.terminator.kind==Term::Kind::ConditionalBranch) &&
            (block.terminator.target==body_id || block.terminator.alternate_target==body_id))) return reject(__LINE__);
        if (body_value(block.terminator.condition) || body_value(block.terminator.value)) return reject(__LINE__);
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return reject(__LINE__);
    }
    const Function::LifetimeTransition* direct_end{};
    std::vector<const Function::LifetimeEnd*> endings;
    for (const auto& event:fn.lifetime_transitions) {
        if (event.block==header || (event.block!=body_id && (body_value(event.address)||body_value(event.count)))) return reject(__LINE__);
        if (event.block!=body_id) continue;
        if (direct_end || event.begin!=begin || event.count ||
            (begin?event.before_instruction>=body.instructions.size():event.before_instruction!=body.instructions.size()))
            return reject(__LINE__);
        direct_end=&event;
    }
    for (const auto& event:fn.lifetime_ends) {
        if (event.block==header || (event.block!=body_id && (body_value(event.address)||body_value(event.relocation_destination)))) return reject(__LINE__);
        if (event.block==body_id) {if (event.relocation_destination) return reject(__LINE__);endings.push_back(&event);}
    }
    if (trace) {
        std::fprintf(stderr,"PROOF_SUFFIX_TRACE body=%zu direct_end=%d endpoints=%zu\n",
            body.instructions.size(),static_cast<int>(direct_end!=nullptr),endings.size());
        for (const auto* event:endings) std::fprintf(stderr,"PROOF_SUFFIX_TRACE end kind=%d position=%zu address=%zu\n",
            static_cast<int>(event->kind),event->before_instruction,event->address?event->address.index():0);
        for (usize index=0;index<body.instructions.size();++index) {
            const auto& ins=body.instructions[index];
            std::fprintf(stderr,"PROOF_SUFFIX_TRACE ir pos=%zu kind=%d op=%d type=%d ptr=%u mut=%d result=%zu args=",index,
                static_cast<int>(ins.kind),static_cast<int>(ins.operation),static_cast<int>(builtin(ins.type)),
                static_cast<unsigned>(ins.type.pointer_depth),static_cast<int>(ins.type.mutable_pointee()),
                ins.result?ins.result.index():0);
            for (auto arg:ins.arguments) std::fprintf(stderr,"%zu,",arg?arg.index():0);
            std::fprintf(stderr,"\n");
        }
    }
    if (begin && !direct_end) return reject(__LINE__);
    if (direct_end?(!endings.empty()):(endings.size()!=2 || endings[0]->kind!=End::IndirectRelinquish ||
        endings[1]->kind!=End::Discard || endings[0]->address!=endings[1]->address ||
        endings[0]->before_instruction!=body.instructions.size() || endings[1]->before_instruction!=body.instructions.size()))
        return reject(__LINE__);
    const auto endpoint=direct_end?direct_end->address:endings[0]->address;
    if (!endpoint || !body_defs.contains(endpoint.index())) return reject(__LINE__);
    const auto* indexed=body_defs.at(endpoint.index());
    // An implicit qualification conversion can wrap the real placement
    // offset. Never recover authority through an explicit readonly cast.
    while (begin && indexed->kind==I::Kind::Conversion) {
        if (indexed->conversion==I::ConversionKind::Explicit || indexed->arguments.size()!=1 ||
            !same_object_type(indexed->type,indexed->operand_type) ||
            !indexed->operand_type.permits_pointer_qualification(indexed->type) ||
            !body_defs.contains(indexed->arguments.front().index())) return reject(__LINE__);
        indexed=body_defs.at(indexed->arguments.front().index());
    }
    if (indexed->kind!=I::Kind::PointerOffset || indexed->operation==K::punc_minus || indexed->arguments.size()!=2)
        return reject(__LINE__);
    // Actual placement lowering drops mutable pointee qualification
    // before calculating the placement pointer. Identify only an
    // implicit non-widening same-pointee conversion chain, preserving the
    // ordinary generated offset/lifetime/store below. The unconverted
    // raw pointer is separate authority for the counted transition.
    auto base_authority=indexed->arguments[0];
    if (begin) for (usize depth=0;depth<64;++depth) {
        const auto found=body_defs.find(base_authority.index());
        if (found==body_defs.end() || found->second->kind!=I::Kind::Conversion) break;
        const auto& conversion=*found->second;
        if (conversion.conversion==I::ConversionKind::Explicit || conversion.arguments.size()!=1 ||
            !conversion.type.pointer_depth || !same_object_type(conversion.type,conversion.operand_type) ||
            !conversion.operand_type.permits_pointer_qualification(conversion.type)) return reject(__LINE__);
        base_authority=conversion.arguments.front();
        if (depth==63) return reject(__LINE__);
    }
    const auto type=indexed->operand_type;
    const auto stride=size(type),alignment=native_alignment(type);
    const auto scalar_integer=[&](Type t) {
        return !t.pointer_depth && !t.reference_access && integer_width(builtin(t),program.target_layout.pointer_size) &&
            builtin(t)!=K::kw_u08 && builtin(t)!=K::kw_bool;
    };
    if (!scalar_integer(type) || !stride || *stride<=0 || !alignment || *alignment<=0 || *stride%*alignment ||
        (direct_end && !same_object_type(direct_end->type,type))) return reject(__LINE__);
    if (!head_defs.contains(cmp.arguments[0].index())) return reject(__LINE__);
    const auto* counter_load=head_defs.at(cmp.arguments[0].index());
    if (counter_load->kind!=I::Kind::Load || counter_load->arguments.size()!=1) return reject(__LINE__);
    try {
        State incoming=state;Frame values=frame;
        const auto run_head=[&](State& path,Frame& environment) {
            for (const auto& ins:head.instructions) {
                if (ins.kind!=I::Kind::FieldAddress && ins.kind!=I::Kind::Load && ins.kind!=I::Kind::Integer && &ins!=&cmp)
                    return reject(__LINE__);
                instruction(fn,ins,path,environment);
            }
            return true;
        };
        if (!run_head(incoming,values)) return reject(__LINE__);
        const auto condition=lookup(values,head.terminator.condition);
        auto no_body=incoming;
        const bool can_exit=assume(no_body,condition,false,head.terminator.span);
        if (!assume(incoming,condition,true,head.terminator.span)) return reject(__LINE__);
        const auto counter=lookup(values,cmp.arguments[0]),bound=lookup(values,cmp.arguments[1]);
        const auto current=affine_value(incoming,counter),target=affine_value(incoming,bound);
        if (!current || !target || !scalar_integer(counter.type) || signed_integer_kind(builtin(counter.type)) ||
            !same_object_type(counter.type,bound.type) || !affine_order(incoming,{},*target) ||
            !(begin?affine_order(incoming,*current,*target,true):affine_order(incoming,*target,*current,true))) return reject(__LINE__);
        const auto counter_address=lookup(values,counter_load->arguments.front());
        const auto exact_base=[&](const Address& address) {
            return address.kind==AddressKind::Region && !address.sum_member && !address.offset_symbol &&
                address.offset.exact() && address.offset.low==0 && !address.scalar_lifetime && !address.prefix_origin;
        };
        if (!exact_base(counter_address.address)) return reject(__LINE__);
        const auto counter_id=counter_address.address.region;
        const auto& slot=incoming.regions.at(counter_id);
        if ((slot.kind!=RegionKind::Stack && slot.kind!=RegionKind::Global) || slot.alive!=Liveness::Live ||
            slot.read_only || slot.storage_ended || slot.backing || slot.placement_object || slot.has_objects() ||
            !slot.fields.empty() || slot.cells.size()!=1 || !slot.cells.contains(0) ||
            !same_object_type(slot.object_type,counter.type) || !same_object_type(slot.cells.at(0).type,counter.type) ||
            slot.cells.at(0).value.symbol!=counter.symbol || !slot.symbolic_cells.empty()) return reject(__LINE__);
        // The carried counter is a real local or semantic field, not a
        // fabricated alias into the source allocation. Preserve this
        // enclosing identity, including an actual internal source global.
        auto owner=counter_id;
        std::set<Id> owner_path;
        while (true) {
            const auto& member=incoming.regions.at(owner);
            if (!owner_path.insert(owner).second || owner_path.size()>64 || member.alive!=Liveness::Live ||
                member.storage_ended || member.backing || member.placement_object ||
                member.discarded_range || member.native_opaque || member.native_module_lease) return reject(__LINE__);
            if (!member.parent) break;
            const auto& parent=incoming.regions.at(member.parent);
            const auto* cls=program.find(parent.object_type.class_type);
            if (!record(parent.object_type) || !cls || parent.kind!=member.kind || parent.owner_frame!=member.owner_frame)
                return reject(__LINE__);
            usize matches=0;
            for (const auto& [index,id]:parent.fields) if (id==owner) {
                if (index>=cls->fields.size() || !same_object_type(cls->fields[index].type,member.object_type))
                    return reject(__LINE__);
                ++matches;
            }
            if (matches!=1) return reject(__LINE__);
            owner=member.parent;
        }
        const auto& owner_region=incoming.regions.at(owner);
        const bool source_global=internal_source_global(incoming,owner);
        if (owner_region.kind!=RegionKind::Stack && (!source_global || incoming.native_unknown_global_observer))
            return reject(__LINE__);
        for (auto id:owner_path) {
            const auto& r=incoming.regions.at(id);
            if (r.native_global_publication_blocked || (r.native_exposed &&
                (r.native_global_publication!=owner || !source_global || incoming.native_unknown_global_observer)))
                return reject(__LINE__);
        }

        // Execute the actual first decrement, counter store and element
        // designation in a detached state. The original loop has no value
        // read or destructor call after this designation.
        State step=incoming;Frame step_frame=values;
        std::map<usize,Address> body_loads;
        const I* decrement{};const I* counter_store{};const I* element_store{};
        Value next,base,element;
        for (usize position=0;position<body.instructions.size();++position) {
            const auto& ins=body.instructions[position];
            if (begin && position==direct_end->before_instruction) {
                if (element.address.kind!=AddressKind::Region || counter_store) return reject(__LINE__);
                const auto actual=lookup(step_frame,endpoint);
                if (actual.address.region!=element.address.region || actual.address.offset!=element.address.offset ||
                    actual.address.offset_symbol!=element.address.offset_symbol) return reject(__LINE__);
                lifetime_transition(step,step_frame,*direct_end);
            }
            switch (ins.kind) {
            case I::Kind::ZeroInitialize:
                if (!begin || !same_object_type(ins.type,type)) return reject(__LINE__);
                instruction(fn,ins,step,step_frame);break;
            case I::Kind::FieldAddress:case I::Kind::Integer:
                instruction(fn,ins,step,step_frame);break;
            case I::Kind::Load: {
                if (!ins.result || ins.arguments.size()!=1 || !scalar(ins.type)) return reject(__LINE__);
                const auto address=lookup(step_frame,ins.arguments.front()).address;
                if (!exact_base(address)) return reject(__LINE__);
                body_loads.emplace(ins.result.index(),address);
                instruction(fn,ins,step,step_frame);break;
            }
            case I::Kind::Conversion:
                if (ins.conversion==I::ConversionKind::Explicit || !ins.type.pointer_depth ||
                    !same_object_type(ins.type,ins.operand_type) ||
                    !ins.operand_type.permits_pointer_qualification(ins.type)) return reject(__LINE__);
                instruction(fn,ins,step,step_frame);break;
            case I::Kind::Binary: {
                if (decrement || ins.operation!=(begin?K::punc_plus:K::punc_minus) || ins.arguments.size()!=2 ||
                    !same_object_type(ins.type,counter.type) || !same_object_type(ins.operand_type,counter.type))
                    return reject(__LINE__);
                const auto left=lookup(step_frame,ins.arguments[0]),right=lookup(step_frame,ins.arguments[1]);
                // An exact value on the first step is not sufficient if
                // the operand is itself the changing counter. Require
                // the actual unit step to be a literal.
                const auto unit=body_defs.find(ins.arguments[1].index());
                if (unit==body_defs.end() || unit->second->kind!=I::Kind::Integer) return reject(__LINE__);
                if (!left.symbol || left.symbol!=counter.symbol || !step.interval(right).exact() ||
                    step.interval(right).low!=1) return reject(__LINE__);
                decrement=&ins;instruction(fn,ins,step,step_frame);next=lookup(step_frame,ins.result);
                break;
            }
            case I::Kind::Store: {
                if (begin && ins.arguments.size()==2 && ins.arguments[0]==endpoint &&
                    same_object_type(ins.type,type) && position>=direct_end->before_instruction) {
                    if (element_store || counter_store) return reject(__LINE__);
                    const auto value=lookup(step_frame,ins.arguments[1]);
                    if (!same_object_type(value.type,type) || !step.interval(value).exact() ||
                        step.interval(value).low!=0) return reject(__LINE__);
                    // Only a literal default value, not a varying load that
                    // happens to equal zero on the representative iteration.
                    const auto found=body_defs.find(ins.arguments[1].index());
                    if (found==body_defs.end() || (found->second->kind!=I::Kind::Integer &&
                        found->second->kind!=I::Kind::ZeroInitialize))
                        return reject(__LINE__);
                    element_store=&ins;instruction(fn,ins,step,step_frame);break;
                }
                if (!decrement || counter_store || ins.arguments.size()!=2 || ins.arguments[1]!=decrement->result ||
                    !same_object_type(ins.type,counter.type)) return reject(__LINE__);
                const auto address=lookup(step_frame,ins.arguments[0]).address;
                if (!exact_base(address) || address.region!=counter_id) return reject(__LINE__);
                counter_store=&ins;instruction(fn,ins,step,step_frame);break;
            }
            case I::Kind::PointerOffset: {
                if (&ins!=indexed || (begin?bool(counter_store):!counter_store)) return reject(__LINE__);
                const auto lowered_base=lookup(step_frame,ins.arguments[0]);
                base=lookup(step_frame,base_authority);
                if (!exact_base(lowered_base.address) || lowered_base.address.region!=base.address.region ||
                    !same_object_type(lowered_base.type,base.type)) return reject(__LINE__);
                const auto index=lookup(step_frame,ins.arguments[1]);
                const auto a=affine_value(step,index),b=affine_value(step,begin?counter:next);
                if (!exact_base(base.address) || !base.type.mutable_pointee() || !a || !b ||
                    !affine_equal(step,*a,*b)) return reject(__LINE__);
                instruction(fn,ins,step,step_frame);element=lookup(step_frame,ins.result);break;
            }
            default:return reject(__LINE__);
            }
        }
        if (!decrement || !counter_store || (begin && !element_store) || base.address.kind!=AddressKind::Region || element.address.kind!=AddressKind::Region)
            return reject(__LINE__);
        const auto backing=base.address.region;
        if (!incoming.regions.contains(backing) || element.address.region!=backing || owner_path.contains(backing))
            return reject(__LINE__);
        const auto& root=incoming.regions.at(backing);
        if (root.kind!=RegionKind::Resource || root.family.empty() || root.alive!=Liveness::Live ||
            root.nullness!=Nullness::NonNull || root.read_only || root.storage_ended || root.parent || root.backing ||
            root.placement_object || root.occupant || root.parameter || root.discarded_range || root.declared_bytes ||
            root.foreign_consumed || root.borrowed_value || root.native_opaque || root.native_module_lease ||
            root.class_tail || root.retired_typed_prefix || !root.object_regions.empty() || !root.fields.empty() ||
            !root.possible_releases.empty()) return reject(__LINE__);
        if (root.native_global_publication_blocked || (root.native_exposed &&
            (root.owner_frame || incoming.native_unknown_global_observer || root.native_global_publication!=owner ||
                !source_global))) return reject(__LINE__);
        if (begin && (!root.symbolic_cells.empty() || root.initialized_all || !root.initialized_ranges.empty() ||
            !root.ended_objects.empty() || !root.retired_prefixes.empty()))
            return reject(__LINE__);
        if (begin) for (const auto& [offset,cell]:root.cells)
            if (offset<0 || offset%*stride || !same_object_type(cell.type,type) ||
                !affine_order(incoming,AffineBound{{},offset / *stride},*current,true))
                return reject(__LINE__);
        const auto known_alignment=proved_alignment(incoming,root);
        if (!known_alignment || *known_alignment<*alignment || !counted_extent_fits(incoming,root,begin?*target:*current,*stride))
            return reject(__LINE__);
        if (root.typed_prefix) {
            if (!same_object_type(root.typed_prefix->type,type) ||
                !affine_equal(incoming,root.typed_prefix->count,*current) ||
                !affine_order(incoming,{},root.typed_prefix->initialized) ||
                !affine_order(incoming,root.typed_prefix->initialized,*current) ||
                (begin && !affine_equal(incoming,root.typed_prefix->initialized,*current)) ||
                root.objects.size()!=root.scalar_lifetimes.size()) return reject(__LINE__);
            for (const auto& [offset,object]:root.objects)
                if (offset<0 || offset%*stride || !same_object_type(object,type) ||
                    !root.scalar_lifetimes.contains(offset) || !root.scalar_lifetimes.at(offset) ||
                    !affine_order(incoming,AffineBound{{},offset / *stride},*current,true)) return reject(__LINE__);
        } else {
            // Complete exact independent lifetimes can retire as a suffix
            // without promoting or inventing initialized values.
            if ((!begin && root.objects.empty()) || root.objects.size()>4096 || root.objects.size()!=root.scalar_lifetimes.size() ||
                !affine_equal(incoming,AffineBound{{},static_cast<i64>(root.objects.size())},*current)) return reject(__LINE__);
            i64 index=0;
            for (const auto& [offset,object]:root.objects) {
                const auto expected=multiply_nonnegative(index++,*stride);
                if (!expected || offset!=*expected || !same_object_type(object,type) ||
                    !root.scalar_lifetimes.contains(offset) || !root.scalar_lifetimes.at(offset) ||
                    (begin && (!root.cells.contains(offset) || !same_object_type(root.cells.at(offset).type,type)))) return reject(__LINE__);
            }
        }
        for (const auto& [id,region]:incoming.regions) if (id!=backing && region.alive!=Liveness::Dead) {
            if (region.parent==backing || region.backing==backing) return reject(__LINE__);
            if ((region.kind==RegionKind::Parameter || region.kind==RegionKind::External) &&
                (!region.cells.empty() || !region.symbolic_cells.empty() || region.has_objects() ||
                    region.initialized_all || !region.initialized_ranges.empty()) &&
                (!incoming.disjoint.contains(pair(id,backing)) || !incoming.disjoint.contains(pair(id,counter_id))))
                return reject(__LINE__);
        }
        // Every load used to recompute the bound or data base is an
        // invariant exact designation; do not let an intermediate pointer
        // load depend on the counter/backing modified by this iteration.
        const auto stable_address=[&](const Address& address) {
            if (!exact_base(address)) return false;
            std::set<Id> seen;
            Id physical{};
            for (auto region=address.region;region;) {
                if (region==backing || region==counter_id || !seen.insert(region).second || seen.size()>64 ||
                    !incoming.regions.contains(region)) return false;
                const auto& r=incoming.regions.at(region);
                if (r.native_global_publication_blocked ||
                    ((r.kind==RegionKind::Parameter || r.kind==RegionKind::External) &&
                        (!incoming.disjoint.contains(pair(region,backing)) ||
                            !incoming.disjoint.contains(pair(region,counter_id))))) return false;
                physical=region;region=r.parent?r.parent:r.backing;
            }
            const bool exact_global=internal_source_global(incoming,physical) && !incoming.native_unknown_global_observer;
            for (auto id:seen) {
                const auto& r=incoming.regions.at(id);
                if (r.native_exposed && (!exact_global || r.native_global_publication!=physical)) return false;
            }
            // An unknown native observer can reenter a source global even
            // when a particular bound field was not passed as an argument.
            if (incoming.regions.at(physical).kind==RegionKind::Global && !exact_global) return false;
            return true;
        };
        std::set<usize> visited;
        const auto stable_value=[&](auto&& self,intermediate::Value::ID id,bool in_body,usize depth)->bool {
            if (!id || depth>=64) return false;
            const auto& defs=in_body?body_defs:head_defs;
            const auto found=defs.find(id.index());
            if (found==defs.end()) {
                // A body operand captured from this repeated header is not
                // an invariant outside-loop SSA value. Check its actual load
                // chain just as a direct body definition.
                if (in_body && head_defs.contains(id.index())) return self(self,id,false,depth+1);
                return (in_body?step_frame:values).values.contains(id.index());
            }
            if (!visited.insert(id.index()).second) return true;
            const auto& ins=*found->second;
            if (ins.kind==I::Kind::Load) {
                if (ins.arguments.size()!=1) return false;
                const auto address=in_body?body_loads.at(id.index()):lookup(values,ins.arguments.front()).address;
                if (!stable_address(address)) return false;
            } else if (ins.kind!=I::Kind::FieldAddress && ins.kind!=I::Kind::Integer && ins.kind!=I::Kind::Conversion)
                return false;
            for (auto arg:ins.arguments) if (!self(self,arg,in_body,depth+1)) return false;
            return true;
        };
        if (!stable_value(stable_value,cmp.arguments[1],false,0)) return reject(__LINE__);
        visited.clear();
        if (!stable_value(stable_value,counter_load->arguments.front(),false,0)) return reject(__LINE__);
        for (const auto& ins:head.instructions) if (ins.kind==I::Kind::Load && &ins!=counter_load)
            if (!stable_address(lookup(values,ins.arguments.front()).address)) return reject(__LINE__);
        visited.clear();
        if (!stable_value(stable_value,indexed->arguments[0],true,0)) return reject(__LINE__);
        for (const auto& [id,address]:body_loads)
            if (address.region!=counter_id && !stable_address(address)) return reject(__LINE__);
        // Recover the actual invariant data pointer in the unmodified
        // incoming state. Never export SSA identities born in the detached
        // first decrement or rely on its refined memory facts.
        std::set<usize> evaluated;
        const auto recover=[&](auto&& self,intermediate::Value::ID id)->bool {
            if (!id) return false;
            const auto found=body_defs.find(id.index());
            if (found==body_defs.end()) return values.values.contains(id.index());
            if (!evaluated.insert(id.index()).second) return true;
            const auto& ins=*found->second;
            for (auto arg:ins.arguments) if (!self(self,arg)) return false;
            instruction(fn,ins,incoming,values);return true;
        };
        if (!recover(recover,indexed->arguments[0])) return reject(__LINE__);
        const auto lowered_base=lookup(values,indexed->arguments[0]);
        const auto actual_base=lookup(values,base_authority);
        if (!exact_base(lowered_base.address) || lowered_base.address.region!=actual_base.address.region ||
            !same_object_type(lowered_base.type,actual_base.type)) return reject(__LINE__);
        if (!exact_base(actual_base.address) || actual_base.address.region!=backing ||
            !actual_base.type.mutable_pointee()) return reject(__LINE__);
        base=actual_base;

        if (begin) {
            // Invariant: the stored counter L equals the complete live and
            // initialized prefix length, and 0 <= L < target fits the
            // actual allocation. The actual first placement/store and
            // unsigned +1 above demonstrate the exact effect. No other
            // instruction can change memory; all repeated data/bound load
            // dependencies are invariant. The same step for arbitrary L
            // constructs vacant slot L and advances to L+1 <= target.
            const auto next_bound=affine_value(step,next);
            const auto actual_index=typed_prefix_index(step,element.address,*stride);
            const auto one_more=affine_add(*current,AffineBound{{},1});
            if (!next_bound || !actual_index || !one_more || !affine_equal(step,*next_bound,*one_more) ||
                !affine_equal(step,*actual_index,*current) || !affine_order(step,*next_bound,*target))
                return reject(__LINE__);
            const auto& after=step.regions.at(backing);
            if (after.alive!=Liveness::Live || after.owner_frame!=root.owner_frame ||
                after.native_exposed!=root.native_exposed ||
                after.native_global_publication!=root.native_global_publication ||
                after.native_global_publication_blocked!=root.native_global_publication_blocked)
                return reject(__LINE__);
            if (after.typed_prefix) {
                if (!affine_equal(step,after.typed_prefix->count,*next_bound) ||
                    !affine_equal(step,after.typed_prefix->initialized,*next_bound)) return reject(__LINE__);
            } else {
                if (!affine_equal(step,AffineBound{{},static_cast<i64>(after.objects.size())},*next_bound) ||
                    !element.address.offset.exact() || element.address.offset_symbol ||
                    !after.cells.contains(element.address.offset.low) ||
                    !same_object_type(after.cells.at(element.address.offset.low).type,type))
                    return reject(__LINE__);
            }
            const auto span=direct_end->span;
            I difference{};difference.kind=I::Kind::Binary;difference.operation=K::punc_minus;
            difference.type=counter.type;difference.operand_type=counter.type;difference.span=span;
            auto added=binary(incoming,difference,bound,counter);
            const auto amount=affine_value(incoming,added);
            const auto finish=amount?affine_add(*current,*amount):std::optional<AffineBound>{};
            if (!amount || !finish || !affine_equal(incoming,*finish,*target) ||
                !affine_order(incoming,{},*amount,true)) return reject(__LINE__);
            auto tail=offset(incoming,*indexed,base,counter);
            const auto tail_index=typed_prefix_index(incoming,tail.address,*stride);
            if (tail.address.kind!=AddressKind::Region || tail.address.region!=backing ||
                !tail_index || !affine_equal(incoming,*tail_index,*current) ||
                !same_object_type(tail.type,base.type) || !base.type.mutable_pointee()) return reject(__LINE__);
            // Only the already-checked original raw mutable pointer
            // authorizes the exact same indexed designation. Keep the
            // actual generated readonly offset and its first store checked.
            tail.type=base.type;
            check_scalar_lifetime(incoming,tail,span);thread_access(incoming,backing,true,span,true);
            added.integer_bits.reset();
            typed_prefix_transition(incoming,tail,added,type,true,span,true);
            auto& result=incoming.regions.at(backing);
            if (!result.typed_prefix || !affine_equal(incoming,result.typed_prefix->count,*target))
                return reject(__LINE__);
            // All new elements are initialized by the checked constant
            // store; preserve old exact cells and generations. Do not
            // manufacture per-element constant values for the compact tail.
            result.typed_prefix->initialized=*target;
            store(incoming,counter_address,bound,counter.type,head.terminator.span);
            incoming.effects.push_back("construct initialized integral suffix by ascending live-prefix induction");
            for (const auto& [id,ins]:body_defs) values.values.erase(id);
            if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
                return reject(__LINE__);
            if (can_exit) {
                auto alternate=LoopExit{std::move(no_body),frame,header};
                if (!run_head(alternate.state,alternate.frame)) return reject(__LINE__);
                alternate.block=exit;alternatives.push_back(std::move(alternate));
            }
            state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
        }

        // Base: execute one checked last-element retirement using the real
        // result of the actual decrement/offset. No scalar value is read.
        const auto next_bound=affine_value(step,next);
        const auto actual_index=typed_prefix_index(step,element.address,*stride);
        const auto one_less=affine_add(*current,AffineBound{{},-1});
        if (!next_bound || !actual_index || !one_less || !affine_equal(step,*next_bound,*one_less) ||
            !affine_equal(step,*actual_index,*next_bound) || !affine_order(step,*target,*next_bound) ||
            !element.type.mutable_pointee()) return reject(__LINE__);
        const auto span=direct_end?direct_end->span:endings.back()->span;
        check_scalar_lifetime(step,element,span);thread_access(step,backing,true,span,true);
        Value one;one.type=counter.type;one.range=Interval::constant(1);one=step.remember(one);
        typed_prefix_transition(step,element,one,type,false,span,true);
        const auto& after=step.regions.at(backing);
        if (after.alive!=Liveness::Live || after.owner_frame!=root.owner_frame ||
            after.native_exposed!=root.native_exposed ||
            after.native_global_publication!=root.native_global_publication ||
            after.native_global_publication_blocked!=root.native_global_publication_blocked) return reject(__LINE__);
        if (after.typed_prefix) {
            if (!affine_equal(step,after.typed_prefix->count,*next_bound)) return reject(__LINE__);
        } else if (!affine_equal(step,AffineBound{{},static_cast<i64>(after.objects.size())},*next_bound))
            return reject(__LINE__);

        // Induction: for any length l>target, l-1 is representable and
        // nonnegative; [0,l) is live, and the same exact last-element effect
        // establishes [0,l-1). The bound/data designations are invariant;
        // the actual generated effect has no other operations. Apply the
        // existing validated suffix transition to the complete range.
        I difference{};difference.kind=I::Kind::Binary;difference.operation=K::punc_minus;
        difference.type=counter.type;difference.operand_type=counter.type;difference.span=span;
        const auto removed=binary(incoming,difference,counter,bound);
        const auto amount=affine_value(incoming,removed);
        const auto finish=amount?affine_add(*target,*amount):std::optional<AffineBound>{};
        if (!amount || !finish || !affine_equal(incoming,*finish,*current) ||
            !affine_order(incoming,{},*amount,true)) return reject(__LINE__);
        const auto suffix=offset(incoming,*indexed,base,bound);
        const auto suffix_index=typed_prefix_index(incoming,suffix.address,*stride);
        if (suffix.address.kind!=AddressKind::Region || suffix.address.region!=backing ||
            !suffix_index || !affine_equal(incoming,*suffix_index,*target) || !suffix.type.mutable_pointee())
            return reject(__LINE__);
        check_scalar_lifetime(incoming,suffix,span);thread_access(incoming,backing,true,span,true);
        typed_prefix_transition(incoming,suffix,removed,type,false,span,true);
        store(incoming,counter_address,bound,counter.type,head.terminator.span);
        incoming.effects.push_back("retire checked integral suffix by descending live-prefix induction");
        for (const auto& [id,ins]:body_defs) values.values.erase(id);
        if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
            return reject(__LINE__);
        if (can_exit) {
            alternatives.push_back({std::move(no_body),frame,header});
            auto& alternate=alternatives.back();
            if (!run_head(alternate.state,alternate.frame)) return reject(__LINE__);
            alternate.block=exit;
        }
        state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
    } catch (const Failure& failure) {
        if (trace) std::fprintf(stderr,"PROOF_SUFFIX_TRACE checked_failure=%s\n",failure.error.message().c_str());
        return reject(__LINE__);
    }
}

bool Engine::summarize_class_lifetime_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id,std::vector<LoopExit>& alternatives) {
    const auto* filter=std::getenv("CRUCIBLE_PROOF_CLASS_LIFETIME_TRACE");
    const auto trace_name=identifiers.find(fn.name);
    const bool trace=filter && *filter && trace_name.find(filter)!=std::string_view::npos;
    const auto reject=[&](int line) {
        if (trace) std::fprintf(stderr,"PROOF_CLASS_LIFETIME_TRACE function=%.*s header=%zu line=%d\n",static_cast<int>(trace_name.size()),trace_name.data(),block_id.index(),line);
        return false;
    };
    if (state.has_children() || state.child_first_id || !state.pending_relinquish.empty()) return reject(__LINE__);
    using End=Function::LifetimeEnd::Kind;
    const auto header=block_id;
    const auto& head=fn.blocks.at(header.index());
    if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return reject(__LINE__);
    const auto& compare_ins=head.instructions.back();
    const bool begin=compare_ins.operation==K::punc_lchevron;
    if (compare_ins.kind!=I::Kind::Binary || compare_ins.result!=head.terminator.condition ||
        (!begin && compare_ins.operation!=K::punc_rchevron) || compare_ins.arguments.size()!=2) return reject(__LINE__);
    const auto body_id=head.terminator.target,exit=head.terminator.alternate_target;
    if (!body_id || body_id==header || !exit || exit==header || body_id==exit) return reject(__LINE__);
    const auto& body=fn.blocks.at(body_id.index());
    if (trace) {
        for (usize index=0;index<body.instructions.size();++index) {
            const auto& ins=body.instructions[index];
            std::fprintf(stderr,"PROOF_CLASS_LIFETIME_TRACE body[%zu] kind=%d result=%zu callee=%zu args=",index,static_cast<int>(ins.kind),ins.result?ins.result.index():0,ins.callee?ins.callee.index():0);
            for (auto arg:ins.arguments) std::fprintf(stderr,"%zu,",arg?arg.index():0);
            std::fprintf(stderr,"\n");
        }
        for (const auto& event:fn.lifetime_ends) if (event.block==body_id)
            std::fprintf(stderr,"PROOF_CLASS_LIFETIME_TRACE end kind=%d at=%zu address=%zu member=%zu\n",static_cast<int>(event.kind),event.before_instruction,event.address?event.address.index():0,event.member_index);
    }
    if (body.terminator.kind!=Term::Kind::Branch || body.terminator.target!=header) return reject(__LINE__);
    std::set<usize> body_defs;
    for (const auto& ins:body.instructions) if (ins.result) body_defs.insert(ins.result.index());
    const auto body_value=[&](intermediate::Value::ID id){return id && body_defs.contains(id.index());};
    for (const auto& block:fn.blocks) if (block.id!=body_id) {
        if (block.id!=header && ((block.terminator.kind==Term::Kind::Branch || block.terminator.kind==Term::Kind::ConditionalBranch) &&
            (block.terminator.target==body_id || block.terminator.alternate_target==body_id))) return reject(__LINE__);
        if (body_value(block.terminator.condition) || body_value(block.terminator.value)) return reject(__LINE__);
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return reject(__LINE__);
    }
    const Function::LifetimeTransition* placement{};
    for (const auto& event:fn.lifetime_transitions) {
        if (event.block==header || (event.block!=body_id && (body_value(event.address)||body_value(event.count)))) return reject(__LINE__);
        if (event.block!=body_id) continue;
        if (event.before_instruction>body.instructions.size() || !begin || placement || !event.begin || event.count || (!record(event.type) && !event.type.pointer_depth)) return reject(__LINE__);
        placement=&event;
    }
    std::vector<const Function::LifetimeEnd*> endings;
    for (const auto& event:fn.lifetime_ends) {
        if (event.block==header || (event.block!=body_id && (body_value(event.address)||body_value(event.relocation_destination)))) return reject(__LINE__);
        if (event.block!=body_id) continue;
        if (event.relocation_destination || begin || event.before_instruction>body.instructions.size()) return reject(__LINE__);
        endings.push_back(&event);
    }
    if (begin!=bool(placement) || (!begin && endings.empty())) return reject(__LINE__);
    const I* counter_load{};const I* bound_load{};
    for (const auto& ins:head.instructions) {
        if (ins.kind==I::Kind::Binary && &ins!=&compare_ins) return reject(__LINE__);
        if (ins.result==compare_ins.arguments[0] && ins.kind==I::Kind::Load) counter_load=&ins;
        if (ins.result==compare_ins.arguments[1] && ins.kind==I::Kind::Load) bound_load=&ins;
    }
    if (!counter_load || counter_load->arguments.size()!=1 || !bound_load || bound_load->arguments.size()!=1)
        return reject(__LINE__);
    try {
        State incoming=state;Frame values=frame;
        const auto run_head=[&](State& path,Frame& environment) {
            for (const auto& ins:head.instructions) {
                if (ins.kind!=I::Kind::FieldAddress && ins.kind!=I::Kind::Load && ins.kind!=I::Kind::Integer &&
                    ins.kind!=I::Kind::Binary) return reject(__LINE__);
                instruction(fn,ins,path,environment);
            }
            return true;
        };
        if (!run_head(incoming,values)) return reject(__LINE__);
        const auto condition=lookup(values,head.terminator.condition);
        auto no_body=incoming;
        const bool can_exit=assume(no_body,condition,false,head.terminator.span);
        if (!assume(incoming,condition,true,head.terminator.span)) return reject(__LINE__);
        const auto counter_address=lookup(values,counter_load->arguments.front());
        if (counter_address.address.kind!=AddressKind::Region || counter_address.address.offset_symbol ||
            !counter_address.address.offset.exact() || counter_address.address.offset.low!=0 || counter_address.address.sum_member)
            return reject(__LINE__);
        const auto counter_id=counter_address.address.region;
        const auto bound_address=lookup(values,bound_load->arguments.front());
        if (bound_address.address.kind!=AddressKind::Region || bound_address.address.offset_symbol ||
            !bound_address.address.offset.exact() || bound_address.address.offset.low!=0 || bound_address.address.sum_member ||
            bound_address.address.region==counter_id) return reject(__LINE__);
        const auto& bound_cell=incoming.regions.at(bound_address.address.region);
        const auto stable_cell=[&](const Region& region) {
            return region.kind==RegionKind::Stack || (incoming.infer_requirements &&
                region.kind==RegionKind::Parameter && region.parameter && region.parent && !region.backing);
        };
        if (!stable_cell(bound_cell) || bound_cell.alive!=Liveness::Live || !bound_cell.cells.contains(0))
            return reject(__LINE__);
        const auto& cell=incoming.regions.at(counter_id);
        const auto counter=lookup(values,compare_ins.arguments[0]),bound=lookup(values,compare_ins.arguments[1]);
        const auto counter_range=incoming.interval(counter),bound_range=incoming.interval(bound);
        if (!stable_cell(cell) || cell.alive!=Liveness::Live || cell.read_only ||
            !cell.cells.contains(0) || cell.cells.at(0).value.symbol!=counter.symbol ||
            !integer_width(builtin(counter.type),program.target_layout.pointer_size) ||
            signed_integer_kind(builtin(counter.type)) || !same_object_type(counter.type,bound.type) ||
            !counter_range.low_known || counter_range.low<0 || !bound_range.low_known || bound_range.low<0)
            return reject(__LINE__);
        // A representative exact index is used only to identify the body
        // wiring. The proof of the complete extent is independent of it.
        State iteration=incoming;Frame iteration_frame=values;
        Value current=counter;
        if (!begin || !counter_range.exact()) {
            // The representative is only a wiring witness, not a real
            // array index or backing extent. Avoid an artificial signed
            // byte-offset overflow when the actual bound is symbolic.
            current=Value{};current.type=counter.type;current.range=Interval::constant(begin?0:1);
            current=iteration.remember(current);
            iteration.regions.at(counter_id).cells.at(0).value=current;
        }
        const I* object_offset{};const I* method_call{};const I* increment{};const I* counter_store{};const I* element_store{};
        usize method_position=body.instructions.size(),offset_position=body.instructions.size();
        Value base,index_value,object_pointer;
        struct DestructionPath {std::vector<usize> slots;Type type;usize position{};};
        std::map<usize,DestructionPath> destruction_paths;
        const auto same_value=[&](const Value& a,const Value& b) {
            return a.symbol && a.symbol==b.symbol;
        };
        for (usize position=0;position<body.instructions.size();++position) {
            const auto& ins=body.instructions[position];
            switch (ins.kind) {
            case I::Kind::FieldAddress:
                if (!begin && object_offset && method_call && ins.arguments.size()==1 && ins.result &&
                    destruction_paths.contains(ins.arguments.front().index())) {
                    const auto& parent=destruction_paths.at(ins.arguments.front().index());
                    const auto* definition=program.find(parent.type.class_type);
                    if (!definition || !record(parent.type) || !same_object_type(parent.type,ins.operand_type) ||
                        ins.field_index>=definition->fields.size() || ins.type.pointer_depth!=1) return reject(__LINE__);
                    auto member=ins.type;member.remove_pointers();member.reference_access=0;
                    if (!same_object_type(member,definition->fields[ins.field_index].type)) return reject(__LINE__);
                    auto slots=parent.slots;slots.push_back(ins.field_index);
                    if (!destruction_paths.emplace(ins.result.index(),DestructionPath{std::move(slots),definition->fields[ins.field_index].type,position}).second)
                        return reject(__LINE__);
                    // This is the emitted semantic member designation, not
                    // a request to materialize the arbitrary representative
                    // index in the real summarized allocation just to check
                    // nested lifetime syntax.
                    break;
                }
                instruction(fn,ins,iteration,iteration_frame);break;
            case I::Kind::Load:case I::Kind::Integer:case I::Kind::NullPointer:
                instruction(fn,ins,iteration,iteration_frame);break;
            case I::Kind::Conversion:
                if (!ins.type.pointer_depth || !ins.operand_type.pointer_depth) return reject(__LINE__);
                instruction(fn,ins,iteration,iteration_frame);break;
            case I::Kind::Binary: {
                if (increment || ins.operation!=(begin?K::punc_plus:K::punc_minus) || ins.arguments.size()!=2 ||
                    !same_object_type(ins.type,counter.type)) return reject(__LINE__);
                const auto left=lookup(iteration_frame,ins.arguments[0]),right=lookup(iteration_frame,ins.arguments[1]);
                if (!same_value(left,current) || !iteration.interval(right).exact() || iteration.interval(right).low!=1)
                    return reject(__LINE__);
                increment=&ins;instruction(fn,ins,iteration,iteration_frame);break;
            }
            case I::Kind::Store: {
                if (begin && placement->type.pointer_depth && object_offset && !element_store &&
                    ins.arguments.size()==2 && same_object_type(ins.type,placement->type) &&
                    ins.arguments[0]==placement->address && placement->before_instruction<=position) {
                    const auto value=lookup(iteration_frame,ins.arguments[1]);
                    if (value.address.kind!=AddressKind::Null || !same_object_type(value.type,placement->type)) return reject(__LINE__);
                    element_store=&ins;break;
                }
                if (counter_store || !increment || ins.arguments.size()!=2 || ins.arguments[1]!=increment->result) return reject(__LINE__);
                const auto address=lookup(iteration_frame,ins.arguments[0]);
                if (address.address.kind!=AddressKind::Region || address.address.region!=counter_id ||
                    address.address.offset_symbol || !address.address.offset.exact() || address.address.offset.low!=0)
                    return reject(__LINE__);
                counter_store=&ins;instruction(fn,ins,iteration,iteration_frame);break;
            }
            case I::Kind::PointerOffset: {
                if (ins.operation==K::punc_minus || object_offset || ins.arguments.size()!=2 || (!record(ins.operand_type) && !ins.operand_type.pointer_depth) ||
                    (!begin && !counter_store) || (begin && counter_store)) return reject(__LINE__);
                base=lookup(iteration_frame,ins.arguments[0]);index_value=lookup(iteration_frame,ins.arguments[1]);
                const auto expected=begin?current:lookup(iteration_frame,increment->result);
                if (!same_value(index_value,expected) || base.address.kind!=AddressKind::Region || base.address.offset_symbol ||
                    !base.address.offset.exact() || base.address.offset.low!=0 || base.address.sum_member)
                    return reject(__LINE__);
                // A pointer conversion can bind the live first class
                // element instead of leaving a raw backing designation.
                // Match ordinary class pointer arithmetic's verified rebase.
                const auto& designated=iteration.regions.at(base.address.region);
                if (designated.placement_object && designated.backing && !designated.parent) {
                    const auto& allocation=iteration.regions.at(designated.backing);
                    const auto live=allocation.object_regions.find(0);
                    if (designated.alive!=Liveness::Live || designated.backing_offset!=0 ||
                        !same_object_type(designated.object_type,ins.operand_type) ||
                        live==allocation.object_regions.end() || live->second!=base.address.region)
                        return reject(__LINE__);
                    base.address={AddressKind::Region,designated.backing,{0,0}};
                }
                const auto stride=size(ins.operand_type);
                const auto index=iteration.interval(index_value);
                if (!stride || !index.exact()) return reject(__LINE__);
                const auto byte_offset=multiply_nonnegative(index.low,*stride);
                if (!byte_offset) return reject(__LINE__);
                object_pointer=base;object_pointer.type=ins.type;object_pointer.address.offset=Interval::constant(*byte_offset);
                object_pointer=iteration.remember(object_pointer);assign(iteration_frame,ins.result,object_pointer);
                object_offset=&ins;offset_position=position;
                if (!begin) destruction_paths.emplace(ins.result.index(),DestructionPath{{},ins.operand_type,position});
                break;
            }
            case I::Kind::Call: {
                if (method_call || !object_offset || ins.arguments.size()!=1 ||
                    builtin(ins.type)!=K::kw_void || ins.result) return reject(__LINE__);
                const auto receiver=lookup(iteration_frame,ins.arguments.front());
                if (receiver.address.kind!=AddressKind::Region || receiver.address.region!=object_pointer.address.region ||
                    receiver.address.offset!=object_pointer.address.offset || receiver.address.offset_symbol)
                    return reject(__LINE__);
                if (begin && (placement->before_instruction!=position || placement->address!=ins.arguments.front()))
                    return reject(__LINE__);
                method_call=&ins;method_position=position;break; // actual body checked in isolated representative
            }
            default:return reject(__LINE__);
            }
        }
        if (!object_offset || !counter_store || !increment ||
            (begin && (placement->type.pointer_depth?(!element_store || method_call):!method_call))) return reject(__LINE__);
        // The representative iteration proves IR wiring only. Recover
        // the actual loop-invariant backing operand in the incoming
        // state, especially a lazily materialized receiver pointer field.
        // Never export a synthetic representative's object identity.
        std::set<usize> stable_active;
        const auto stable_value=[&](auto&& self,intermediate::Value::ID id)->bool {
            if (!id || id==counter_load->result || id==increment->result) return reject(__LINE__);
            if (!body_defs.contains(id.index())) return values.values.contains(id.index());
            if (!stable_active.insert(id.index()).second) return reject(__LINE__);
            const auto* definition=static_cast<const I*>(nullptr);
            for (const auto& instruction:body.instructions) if (instruction.result==id) {definition=&instruction;break;}
            if (!definition || (&*definition>=&body.instructions[offset_position]) ||
                (definition->kind!=I::Kind::FieldAddress && definition->kind!=I::Kind::Load &&
                 definition->kind!=I::Kind::Conversion && definition->kind!=I::Kind::Integer)) return reject(__LINE__);
            for (auto argument:definition->arguments) if (!self(self,argument)) return reject(__LINE__);
            if (definition->kind==I::Kind::Load) {
                const auto address=lookup(values,definition->arguments.front());
                if (address.address.kind!=AddressKind::Region || address.address.region==counter_id) return reject(__LINE__);
                const auto& source=incoming.regions.at(address.address.region);
                const auto& count_cell=incoming.regions.at(counter_id);
                if ((source.kind==RegionKind::Parameter || count_cell.kind==RegionKind::Parameter) &&
                    !incoming.disjoint.contains(pair(address.address.region,counter_id))) {
                    // Independent semantic fields of an input record
                    // establish their exact disjoint layout on access.
                    if (source.kind==RegionKind::Parameter && count_cell.kind==RegionKind::Parameter) return reject(__LINE__);
                }
            }
            instruction(fn,*definition,incoming,values);
            stable_active.erase(id.index());return true;
        };
        if (!stable_value(stable_value,object_offset->arguments[0])) return reject(__LINE__);
        base=lookup(values,object_offset->arguments[0]);
        if (base.address.kind!=AddressKind::Region || base.address.offset_symbol ||
            !base.address.offset.exact() || base.address.offset.low!=0 || base.address.sum_member) return reject(__LINE__);
        {
            const auto& designated=incoming.regions.at(base.address.region);
            if (designated.placement_object && designated.backing && !designated.parent) {
                const auto& allocation=incoming.regions.at(designated.backing);
                const auto live=allocation.object_regions.find(0);
                if (designated.alive!=Liveness::Live || designated.backing_offset!=0 ||
                    !same_object_type(designated.object_type,object_offset->operand_type) ||
                    live==allocation.object_regions.end() || live->second!=base.address.region)
                    return reject(__LINE__);
                base.address={AddressKind::Region,designated.backing,{0,0}};
            }
        }
        const auto type=object_offset->operand_type;
        const auto stride=size(type),alignment=native_alignment(type);
        const auto* cls=program.find(type.class_type);
        if (!stride || *stride<=0 || !alignment || *alignment<=0 || *stride%*alignment ||
            !cls || (begin && !same_object_type(placement->type,type))) return reject(__LINE__);
        const auto backing=base.address.region;
        auto& root=incoming.regions.at(backing);
        const bool input_backing=root.kind==RegionKind::Parameter && root.parameter && incoming.infer_requirements &&
            !root.parent && !root.backing && (!root.object_type.class_type || same_object_type(root.object_type,type));
        if ((!input_backing && (root.kind!=RegionKind::Resource || root.alive!=Liveness::Live || root.nullness!=Nullness::NonNull)) ||
            root.alive==Liveness::Dead || root.nullness==Nullness::Null || root.read_only || root.discarded_range || root.foreign_consumed || root.declared_bytes || root.typed_prefix ||
            root.retired_typed_prefix || root.parent || root.backing) return reject(__LINE__);
        for (auto origin:{counter_id,bound_address.address.region})
            for (auto ancestor=origin;ancestor;) {
                if (ancestor==backing) return reject(__LINE__);
                const auto& region=incoming.regions.at(ancestor);
                ancestor=region.backing?region.backing:region.parent;
            }
        const auto* method=method_call?program.find(method_call->callee):nullptr;
        if (method_call && !method) return reject(__LINE__);
        const auto extent_bound=[&](const State& path,const Region::ClassTail& tail) {
            return affine_interval(path,tail.end,tail.end_symbol);
        };
        const auto current_count=affine_value(incoming,counter),target_count=affine_value(incoming,bound);
        if (!current_count || !target_count) return reject(__LINE__);
        const auto separate_input_backing=[&] {
            for (const auto& [id,other]:incoming.regions) if (id!=backing && other.kind==RegionKind::Parameter &&
                (other.parent || record(other.object_type) || other.has_objects()) && !incoming.disjoint.contains(pair(id,backing))) {
                incoming.require("independent class allocation backing distinct from "+describe_region(incoming,id),head.terminator.span);
                incoming.disjoint.insert(pair(id,backing));
            }
            root.alive=Liveness::Live;root.nullness=Nullness::NonNull;
        };
        if (begin) {
            if (!root.class_tail && !input_backing && counter_range.exact() &&
                bound_range.high_known && bound_range.high<=64) return reject(__LINE__);
            const bool starts_empty=affine_equal(incoming,*current_count,{});
            const auto first=starts_empty?0:counter_range.low;
            const auto first_byte=multiply_nonnegative(first,*stride);
            const auto known_alignment=proved_alignment(incoming,root);
            if ((!first_byte && !root.class_tail && !input_backing) ||
                (!input_backing && (!known_alignment || *known_alignment<*alignment ||
                !counted_extent_fits(incoming,root,*target_count,*stride)))) return reject(__LINE__);
            std::optional<Value> prototype;
            if (type.pointer_depth) {
                if (!element_store || method) return reject(__LINE__);
                prototype=lookup(iteration_frame,element_store->arguments[1]);
            } else prototype=uniform_class_probe(method,type,nullptr,placement->span);
            if (!prototype) return reject(__LINE__);
            if (root.class_tail) {
                const auto end=extent_bound(incoming,*root.class_tail);
                if (!same_object_type(root.class_tail->type,type) || !end || !affine_equal(incoming,*end,*current_count))
                    return reject(__LINE__);
                if (!root.class_tail->opaque_input) {
                    const auto old=preservation_value(incoming,root.class_tail->prototype);
                    const auto fresh=preservation_value(incoming,*prototype);
                    if (!old || !fresh || *old!=*fresh) return reject(__LINE__);
                }
                root.class_tail->end=bound_range;root.class_tail->end_symbol=bound.symbol;
            } else {
                if (!counter_range.exact() && !starts_empty && !input_backing) return reject(__LINE__);
                for (const auto& [offset,object_type]:root.objects) {
                    const auto end=add(offset,size(object_type).value_or(0));
                    if (!end || !first_byte || *end>*first_byte) return reject(__LINE__);
                }
                if (!root.ended_objects.empty() || !root.symbolic_cells.empty()) return reject(__LINE__);
                if (input_backing && !affine_equal(incoming,*current_count,{})) {
                    if (root.class_range_known || !root.objects.empty()) return reject(__LINE__);
                    incoming.require(describe_region(incoming,backing)+" requires incoming live independent class elements before growth",placement->span);
                    root.class_tail=Region::ClassTail{type,0,bound_range,bound.symbol,{},true};
                } else root.class_tail=Region::ClassTail{type,first,bound_range,bound.symbol,std::move(*prototype),false};
            }
            if (input_backing) {
                incoming.require(describe_region(incoming,backing)+" requires aligned writable vacant class backing through growth bound",placement->span);
                separate_input_backing();
            }
            root.class_range_known=true;root.construction_origin=placement->span;
            root.initialized_all=false;root.initialized_ranges.clear();
            for (auto at=root.cells.begin();at!=root.cells.end();) {
                const auto end=add(at->first,size(at->second.type).value_or(0));
                if (!end || !first_byte || *end>*first_byte) at=root.cells.erase(at);else ++at;
            }
            store(incoming,counter_address,bound,counter.type,head.terminator.span);
            incoming.effects.push_back("prove class constructors and extend live range to loop bound");
            for (auto id:body_defs) values.values.erase(id);
            if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
                return reject(__LINE__);
            if (can_exit) {
                alternatives.push_back({std::move(no_body),frame,header});
                auto& alternative=alternatives.back();
                if (!run_head(alternative.state,alternative.frame)) return reject(__LINE__);
                alternative.block=exit;
            }
            state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
        }
        if (!root.class_tail) {
            if (!input_backing || root.class_range_known || !root.objects.empty() || !root.object_regions.empty()) return reject(__LINE__);
            incoming.require(describe_region(incoming,backing)+" requires the actual live independent class prefix through the incoming length",head.terminator.span);
            separate_input_backing();
            root.class_tail=Region::ClassTail{type,0,counter_range,counter.symbol,{},true};
            root.class_range_known=true;
        }
        if (!same_object_type(root.class_tail->type,type)) return reject(__LINE__);
        const auto tail=*root.class_tail;
        const auto end=extent_bound(incoming,tail);
        if (!end || !affine_equal(incoming,*end,*current_count) ||
            !affine_order(incoming,*target_count,*current_count,true)) return reject(__LINE__);
        const AffineBound first_bound{{},tail.first};
        const bool whole=affine_order(incoming,*target_count,first_bound);
        const bool partial=affine_order(incoming,first_bound,*target_count);
        if (!whole && !partial) return reject(__LINE__);
        const AffineBound cut=whole?first_bound:*target_count;
        // Trivial semantic member destruction may end a nested scalar-only
        // record tree. The actual loop instruction scan above admits a
        // single checked complete-object destructor call; any additional
        // nested destructor invocation or independent transition still
        // rejects this summary instead of being silently omitted.
        const auto semantic_scalar_tree=[&](auto&& self,Type current,usize depth)->bool {
            if (depth>64 || current.reference_access) return reject(__LINE__);
            if (scalar(current)) return true;
            const auto* nested=program.find(current.class_type);
            return !tail.opaque_input && nested && record(current) && std::all_of(nested->fields.begin(),nested->fields.end(),[&](const auto& field){return self(self,field.type,depth+1);});
        };        // Verify the exact emitted semantic destruction tree in source order.
        // A nested member path is meaningful only if its actual FieldAddress
        // instructions were recognized above. No second destructor call or
        // unaccounted instruction can be omitted by this summary.
        bool relinquished=false,discarded=false;
        using Path=std::vector<usize>;
        std::set<Path> checked,members;
        for (const auto* event:endings) {
            const auto found=destruction_paths.find(event->address.index());
            if (found==destruction_paths.end() || event->before_instruction<=found->second.position || discarded) return reject(__LINE__);
            const auto& path=found->second.slots;const auto expected=found->second.type;
            if (event->kind==End::IndirectRelinquish && path.empty() && !relinquished && event->before_instruction<=method_position) relinquished=true;
            else if (event->kind==End::CheckDestroy && relinquished && record(expected)) {
                if (path.empty()) {
                    if (!method_call || event->before_instruction!=method_position) return reject(__LINE__);
                } else {
                    auto parent=path;parent.pop_back();
                    if (!checked.contains(parent) || members.contains(path) || !semantic_scalar_tree(semantic_scalar_tree,expected,0) ||
                        event->before_instruction<=method_position) return reject(__LINE__);
                }
                if (!checked.insert(path).second) return reject(__LINE__);
            } else if (event->kind==End::DestroyMember && checked.contains(path) && !members.contains(path) && event->before_instruction>method_position) {
                const auto* enclosing=program.find(expected.class_type);
                if (!enclosing || !record(expected) || event->member_index>=enclosing->fields.size()) return reject(__LINE__);
                const auto type=enclosing->fields[event->member_index].type;
                if (!semantic_scalar_tree(semantic_scalar_tree,type,0)) return reject(__LINE__);
                auto member=path;member.push_back(event->member_index);
                if (record(type)) {
                    if (!checked.contains(member)) return reject(__LINE__);
                    const auto* nested=program.find(type.class_type);
                    if (!nested) return reject(__LINE__);
                    for (usize child=0;child<nested->fields.size();++child) {
                        auto required=member;required.push_back(child);
                        if (!members.contains(required)) return reject(__LINE__);
                    }
                }
                if (!members.insert(std::move(member)).second) return reject(__LINE__);
            } else if (event->kind==End::Discard && path.empty() && relinquished && (!method_call || event->before_instruction>method_position)) discarded=true;
            else return reject(__LINE__);
        }
        std::set<Path> expected_members,expected_checks;
        const auto expected_tree=[&](auto&& self,Type current,Path path,usize depth)->bool {
            if (depth>64) return reject(__LINE__);
            if (scalar(current)) return true;
            const auto* definition=program.find(current.class_type);
            if (!definition || !record(current)) return reject(__LINE__);
            expected_checks.insert(path);
            for (usize index=0;index<definition->fields.size();++index) {
                auto child=path;child.push_back(index);expected_members.insert(child);
                if (!self(self,definition->fields[index].type,std::move(child),depth+1)) return reject(__LINE__);
            }
            return true;
        };
        if (!relinquished || !discarded || !expected_tree(expected_tree,type,{},0) ||
            expected_members!=members || expected_checks!=checked) return reject(__LINE__);        if (tail.opaque_input) {
            if (!incoming.infer_requirements || !input_class_destructor_probe(method,type,head.terminator.span)) return reject(__LINE__);
            incoming.require(describe_region(incoming,backing)+" requires every retired element to establish its actual destructor obligations, with owned releases disjoint from retained live state",head.terminator.span);
            // Unknown per-element pointees are not retained as uniform
            // values or preserved aliases. Actual callers replay each
            // materially known element's complete transition.
            for (auto& [id,other]:incoming.regions)
                if (id!=backing && other.kind==RegionKind::Parameter && !other.parent &&
                    !record(other.object_type) && !incoming.disjoint.contains(pair(id,backing))) {
                    incoming.require(describe_region(incoming,id)+" must not be invalidated by a retired class element",head.terminator.span);
                    other.cells.clear();other.symbolic_cells.clear();
                }
        } else if (!type.pointer_depth && !uniform_class_probe(method,type,&tail.prototype,head.terminator.span)) return reject(__LINE__);

        // A materialized element may have arbitrary checked mutable state
        // and nested ownership. Execute its actual destructor, preserving
        // retained identities and ending retired ones individually.
        std::vector<std::pair<i64,Id>> elements;
        const auto first_byte=multiply_nonnegative(tail.first,*stride);
        if (!first_byte) return reject(__LINE__);
        for (const auto& [offset,id]:root.object_regions) if (offset>=*first_byte)
            elements.emplace_back(offset,id);
        std::reverse(elements.begin(),elements.end()); // native destruction order
        std::vector<State> paths{std::move(incoming)};
        const auto destroy=[&](State path,i64 offset,Id id)->std::vector<State> {
            auto& object=path.regions.at(id);
            if (object.alive!=Liveness::Live || !object.placement_object || object.backing!=backing ||
                object.backing_offset!=offset || object.parent || !same_object_type(object.object_type,type) ||
                object.declared_bytes || object.has_objects() || !path.pending_relinquish.emplace(id,frame.id).second)
                return {};
            thread_access(path,id,true,head.terminator.span,true);
            const auto prior_elements=path.regions.at(backing).object_regions;
            Value receiver;receiver.type=type;++receiver.type.pointer_depth;receiver.type.set_mutable_pointee(true);
            receiver.address={AddressKind::Region,id,{0,0}};receiver=path.remember(receiver);
            std::vector<Outcome> outcomes;
            if (method) {
                auto argument=receiver;argument.type=method->parameters.front().type;
                guard_native_stack(head.terminator.span);
                outcomes=invoke(*method,std::move(path),{argument},frame.id,head.terminator.span);
            } else outcomes.push_back({std::move(path),{},false});
            std::vector<State> retired;
            for (auto& outcome:outcomes) {
                if (outcome.terminated) return {};
                auto& current=outcome.state;
                auto& actual=current.regions.at(id);
                auto& allocation=current.regions.at(backing);
                if (actual.alive!=Liveness::Live || actual.has_objects() || actual.declared_bytes ||
                    allocation.alive!=Liveness::Live || allocation.discarded_range ||
                    allocation.object_regions!=prior_elements ||
                    !allocation.class_tail || allocation.class_tail->end_symbol!=tail.end_symbol ||
                    !current.pending_relinquish.contains(id) || current.pending_relinquish.at(id)!=frame.id)
                    return {};
                for (const auto* event:endings) if (event->kind==End::DestroyMember || event->kind==End::CheckDestroy) {
                    const auto& designation=destruction_paths.at(event->address.index());
                    auto parent=receiver;auto parent_type=type;
                    for (auto slot:designation.slots) {
                        const auto* definition=program.find(parent_type.class_type);
                        if (!definition || slot>=definition->fields.size()) return {};
                        parent=field_address(current,parent,parent_type,slot,event->span);
                        parent_type=definition->fields[slot].type;
                    }
                    const auto& enclosing=current.regions.at(parent.address.region);
                    if (enclosing.alive!=Liveness::Live || enclosing.discarded_range || !same_object_type(enclosing.object_type,designation.type)) return {};
                    if (event->kind==End::CheckDestroy) continue; // exact source check; the sole parent body was executed above
                    const auto* definition=program.find(parent_type.class_type);
                    if (!definition || event->member_index>=definition->fields.size()) return {};
                    const auto member=field_address(current,parent,parent_type,event->member_index,event->span);
                    auto& child=current.regions.at(member.address.region);
                    if (child.alive!=Liveness::Live || child.discarded_range || child.has_objects() || child.declared_bytes ||
                        current.pending_relinquish.contains(member.address.region)) return {};
                    if (record(child.object_type)) {
                        const auto* nested=program.find(child.object_type.class_type);
                        if (!nested || child.fields.size()!=nested->fields.size()) return {};
                        for (const auto& [slot,descendant]:child.fields) {
                            const auto& ended=current.regions.at(descendant);
                            if (slot>=nested->fields.size() || ended.parent!=member.address.region || ended.alive!=Liveness::Dead ||
                                ended.has_objects() || ended.declared_bytes || current.pending_relinquish.contains(descendant)) return {};
                        }
                    }
                    const auto remember_end=[&](auto&& self,Id ended)->void {
                        auto& target=current.regions.at(ended);target.explicit_end_origin=event->span;
                        for (const auto& [slot,field]:target.fields) self(self,field);
                    };
                    remember_end(remember_end,member.address.region);
                    end_stack(current,member.address.region,event->span);
                }                current.pending_relinquish.erase(id);actual.explicit_end_origin=head.terminator.span;
                allocation.object_regions.erase(offset);allocation.objects.erase(offset);
                end_stack(current,id,head.terminator.span);
                retired.push_back(std::move(current));
            }
            return retired;
        };
        for (const auto& [offset,id]:elements) {
            std::vector<State> next;
            const AffineBound index{{},offset / *stride};
            for (auto& path:paths) {
                if (!class_tail_contains(path,path.regions.at(backing),offset)) return reject(__LINE__);
                if (affine_order(path,index,cut,true)) {
                    next.push_back(std::move(path));continue;
                }
                if (!affine_order(path,cut,index)) {
                    // A symbolic cut can fall on either side of a real
                    // materialized element. Fork on the actual count value,
                    // retaining both possible lifetime transitions.
                    if (whole || !bound.symbol) return reject(__LINE__);
                    Value limit;limit.type=bound.type;limit.range=Interval::constant(offset / *stride);
                    limit=path.remember(limit);
                    Value condition;condition.type=lookup(values,head.terminator.condition).type;
                    condition.condition=Value::Condition{K::punc_lchevron_equal,bound.symbol,limit.symbol};
                    condition.range={0,1};condition=path.remember(condition);
                    auto retained=path;
                    if (assume(retained,condition,false,head.terminator.span)) next.push_back(std::move(retained));
                    if (!assume(path,condition,true,head.terminator.span)) continue;
                }
                auto destructor_states=destroy(std::move(path),offset,id);
                if (destructor_states.empty()) return reject(__LINE__);
                next.insert(next.end(),std::make_move_iterator(destructor_states.begin()),std::make_move_iterator(destructor_states.end()));
            }
            paths=std::move(next);
            if (paths.empty() || paths.size()>128) return reject(__LINE__);
        }
        if (paths.empty()) return reject(__LINE__);
        for (auto id:body_defs) values.values.erase(id);
        std::vector<LoopExit> completed;
        for (auto& path:paths) {
            auto& allocation=path.regions.at(backing);
            Value shortened=bound;
            if (whole) {
                allocation.class_tail.reset();shortened={};shortened.type=counter.type;
                shortened.range=Interval::constant(tail.first);shortened=path.remember(shortened);
            } else {
                allocation.class_tail->end=path.interval(bound);allocation.class_tail->end_symbol=bound.symbol;
            }
            allocation.class_range_known=true;
            store(path,counter_address,shortened,counter.type,head.terminator.span);
            path.effects.push_back("end the proved class suffix and its materialized ownership obligations");
            auto continuation=values;
            if (!whole && (!run_head(path,continuation) ||
                !assume(path,lookup(continuation,head.terminator.condition),false,head.terminator.span)))
                return reject(__LINE__);
            completed.push_back({std::move(path),std::move(continuation),whole?header:exit});
        }
        if (can_exit) {
            alternatives.push_back({std::move(no_body),frame,header});
            auto& alternative=alternatives.back();
            if (!run_head(alternative.state,alternative.frame)) return reject(__LINE__);
            alternative.block=exit;
        }
        for (usize index=1;index<completed.size();++index)
            alternatives.push_back(std::move(completed[index]));
        state=std::move(completed.front().state);frame=std::move(completed.front().frame);
        frame.visits[header.index()]=0;block_id=completed.front().block;return true;
    } catch (const Failure&) {return reject(__LINE__);}
}
// Generated fieldwise moves of scalar-member records preserve each
// element's state and transfer, rather than duplicate, its ownership.
// Recognize the actual emitted loads/stores/lifetime endpoints; custom
// move constructors and observable loop effects are not generalized.
bool Engine::summarize_class_relocation_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id,std::vector<LoopExit>& alternatives) {
    using End=Function::LifetimeEnd::Kind;
    const auto header=block_id;
    const auto* filter=std::getenv("CRUCIBLE_PROOF_RELOCATION_TRACE");
    const auto trace_name=identifiers.find(fn.name);
    const bool trace=filter && *filter && trace_name.find(filter)!=std::string_view::npos;
    const auto reject=[&](int line) {
        if (trace) std::fprintf(stderr,"PROOF_RELOCATION_TRACE function=%.*s header=%zu line=%d\n",
            static_cast<int>(trace_name.size()),trace_name.data(),header.index(),line);
        return false;
    };
    if (state.has_children() || state.child_first_id || !state.pending_relinquish.empty()) return reject(__LINE__);
    const auto& head=fn.blocks.at(header.index());
    if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return reject(__LINE__);
    const auto& cmp=head.instructions.back();
    if (cmp.kind!=I::Kind::Binary || cmp.operation!=K::punc_lchevron ||
        cmp.result!=head.terminator.condition || cmp.arguments.size()!=2) return reject(__LINE__);
    const auto body_id=head.terminator.target,exit=head.terminator.alternate_target;
    if (!body_id || body_id==header || !exit || exit==header || body_id==exit) return reject(__LINE__);
    const auto& main_body=fn.blocks.at(body_id.index());
    if (main_body.terminator.kind!=Term::Kind::Branch) return reject(__LINE__);
    // A native for-loop can place its increment in a separate straight
    // latch block. Treat that exact linear sequence as one iteration.
    auto body=main_body;
    Function::BasicBlock::ID latch{};
    const auto latch_start=body.instructions.size();
    if (main_body.terminator.target!=header) {
        latch=main_body.terminator.target;
        if (!latch || latch==body_id || latch==exit) return reject(__LINE__);
        const auto& increment=fn.blocks.at(latch.index());
        if (increment.terminator.kind!=Term::Kind::Branch || increment.terminator.target!=header) return reject(__LINE__);
        body.instructions.insert(body.instructions.end(),increment.instructions.begin(),increment.instructions.end());
        body.terminator=increment.terminator;
    }
    const auto in_loop=[&](Function::BasicBlock::ID id) {return id==body_id || (latch && id==latch);};
    std::map<usize,usize> defs;
    for (usize index=0;index<body.instructions.size();++index)
        if (body.instructions[index].result) defs.emplace(body.instructions[index].result.index(),index);
    const auto defined=[&](intermediate::Value::ID id)->const I* {
        if (!id) return nullptr;
        const auto at=defs.find(id.index());
        return at==defs.end()?nullptr:&body.instructions[at->second];
    };
    const auto body_value=[&](intermediate::Value::ID id) {return id && defs.contains(id.index());};
    for (const auto& block:fn.blocks) if (!in_loop(block.id)) {
        if (block.id!=header && ((block.terminator.kind==Term::Kind::Branch || block.terminator.kind==Term::Kind::ConditionalBranch) &&
            (in_loop(block.terminator.target) || in_loop(block.terminator.alternate_target)))) return reject(__LINE__);
        if (body_value(block.terminator.condition)||body_value(block.terminator.value)) return reject(__LINE__);
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return reject(__LINE__);
    }
    std::optional<Function::LifetimeTransition> placement_value;
    std::optional<Function::LifetimeEnd> relinquish_value,discard_value;
    for (auto event:fn.lifetime_transitions) {
        if (event.block==header || (!in_loop(event.block) && (body_value(event.address)||body_value(event.count)))) return reject(__LINE__);
        if (!in_loop(event.block)) continue;
        if (latch && event.block==latch) event.before_instruction+=latch_start;
        const bool integral=!event.type.pointer_depth && !event.type.reference_access &&
            integer_width(builtin(event.type),program.target_layout.pointer_size) &&
            builtin(event.type)!=K::kw_u08 && builtin(event.type)!=K::kw_bool;
        if (placement_value || !event.begin || event.count || (!record(event.type) && !event.type.pointer_depth && !integral) ||
            event.before_instruction>body.instructions.size()) return reject(__LINE__);
        placement_value=event;
    }
    for (auto event:fn.lifetime_ends) {
        if (event.block==header || (!in_loop(event.block) && (body_value(event.address)||body_value(event.relocation_destination)))) return reject(__LINE__);
        if (!in_loop(event.block)) continue;
        if (event.relocation_destination) return reject(__LINE__);
        if (latch && event.block==latch) event.before_instruction+=latch_start;
        if (event.before_instruction>body.instructions.size()) return reject(__LINE__);
        if (event.kind==End::IndirectRelinquish && !relinquish_value && !discard_value) relinquish_value=event;
        else if (event.kind==End::Discard && relinquish_value && !discard_value && event.address==relinquish_value->address) discard_value=event;
        else return reject(__LINE__);
    }
    const auto* placement=placement_value?&*placement_value:nullptr;
    const auto* relinquish=relinquish_value?&*relinquish_value:nullptr;
    const auto* discard=discard_value?&*discard_value:nullptr;
    if (!placement || !relinquish || !discard || placement->address==relinquish->address ||
        discard->before_instruction<=relinquish->before_instruction) return reject(__LINE__);
    const auto type=placement->type;
    if (trace) {
        std::fprintf(stderr,"PROOF_RELOCATION_TRACE shape builtin=%d pointer_depth=%u place=%zu relinquish=%zu discard=%zu\n",
            static_cast<int>(builtin(type)),static_cast<unsigned>(type.pointer_depth),
            placement->before_instruction,relinquish->before_instruction,discard->before_instruction);
        const auto dump=[&](const char* block,const std::vector<I>& instructions) {
            for (usize pos=0;pos<instructions.size();++pos) {
                const auto& ins=instructions[pos];
                std::fprintf(stderr, "PROOF_RELOCATION_TRACE ir=%s pos=%zu kind=%d op=%d type=%d ptr=%u conversion=%d mutable=%d result=%zu args=",block,pos,
                    static_cast<int>(ins.kind),static_cast<int>(ins.operation),static_cast<int>(builtin(ins.type)),
                    static_cast<unsigned>(ins.type.pointer_depth),static_cast<int>(ins.conversion),
                    static_cast<int>(ins.type.mutable_pointee()),ins.result?ins.result.index():0);
                for (auto arg:ins.arguments) std::fprintf(stderr,"%zu,",arg?arg.index():0);
                std::fprintf(stderr,"\n");
            }
        };
        dump("header",head.instructions);dump("body",body.instructions);
    }
    const bool integral_move=!type.pointer_depth && !type.reference_access &&
        integer_width(builtin(type),program.target_layout.pointer_size) &&
        builtin(type)!=K::kw_u08 && builtin(type)!=K::kw_bool;
    const auto* cls=program.find(type.class_type);
    const auto stride=size(type),alignment=native_alignment(type);
    if (!cls || !stride || *stride<=0 || !alignment || *alignment<=0 || *stride%*alignment ||
        (!type.pointer_depth && std::any_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return !scalar(field.type); })))
        return reject(__LINE__);
    std::set<usize> accounted;
    const auto mark=[&](auto&& self,intermediate::Value::ID id)->void {
        const auto* ins=defined(id);
        if (!ins || !accounted.insert(defs.at(id.index())).second) return;
        for (auto arg:ins->arguments) self(self,arg);
    };
    const auto strip=[&](intermediate::Value::ID id) {
        for (usize depth=0;depth<16;++depth) {
            const auto* ins=defined(id);
            if (!ins || ins->kind!=I::Kind::Conversion) break;
            if (ins->arguments.size()!=1 || !ins->type.pointer_depth || !ins->operand_type.pointer_depth ||
                !same_object_type(ins->type,ins->operand_type)) return intermediate::Value::ID{};
            id=ins->arguments.front();
        }
        return id;
    };
    const auto dst_id=strip(placement->address),src_id=strip(relinquish->address);
    const auto* dst_offset=defined(dst_id);const auto* src_offset=defined(src_id);
    if (!dst_offset || !src_offset || dst_offset==src_offset ||
        dst_offset->kind!=I::Kind::PointerOffset || src_offset->kind!=I::Kind::PointerOffset ||
        dst_offset->operation==K::punc_minus || src_offset->operation==K::punc_minus ||
        dst_offset->arguments.size()!=2 || src_offset->arguments.size()!=2 ||
        !same_object_type(dst_offset->operand_type,type) || !same_object_type(src_offset->operand_type,type) ||
        defs.at(dst_id.index())>=placement->before_instruction || defs.at(src_id.index())>=relinquish->before_instruction)
        return reject(__LINE__);
    mark(mark,placement->address);mark(mark,relinquish->address);
    const I* counter_load{};const I* bound_load{};
    for (const auto& ins:head.instructions) {
        if (ins.kind==I::Kind::Binary && &ins!=&cmp) return reject(__LINE__);
        if (ins.result==cmp.arguments[0] && ins.kind==I::Kind::Load) counter_load=&ins;
        if (ins.result==cmp.arguments[1] && ins.kind==I::Kind::Load) bound_load=&ins;
    }
    if (!counter_load || counter_load->arguments.size()!=1 ||
        (!integral_move && !bound_load) || (bound_load && bound_load->arguments.size()!=1)) return reject(__LINE__);
    // The integral loop can compare to a literal or an invariant existing
    // SSA scalar, not just a field/local load. The actual run_head below
    // still evaluates and checks the comparison and its exact bound.
    try {
        State incoming=state;Frame values=frame;
        const auto run_head=[&](State& path,Frame& environment) {
            for (const auto& ins:head.instructions) {
                if (ins.kind!=I::Kind::FieldAddress && ins.kind!=I::Kind::Load && ins.kind!=I::Kind::Integer &&
                    ins.kind!=I::Kind::Binary) return reject(__LINE__);
                instruction(fn,ins,path,environment);
            }
            return true;
        };
        if (!run_head(incoming,values)) return reject(__LINE__);
        const auto condition=lookup(values,head.terminator.condition);
        auto no_body=incoming;
        const bool can_exit=assume(no_body,condition,false,head.terminator.span);
        if (!assume(incoming,condition,true,head.terminator.span)) return reject(__LINE__);
        const auto counter=lookup(values,cmp.arguments[0]),bound=lookup(values,cmp.arguments[1]);
        const auto current=affine_value(incoming,counter),count=affine_value(incoming,bound);
        if (!current || !count || !affine_equal(incoming,*current,{}) ||
            !affine_order(incoming,{},*count,true) || !integer_width(builtin(counter.type),program.target_layout.pointer_size) ||
            signed_integer_kind(builtin(counter.type)) || !same_object_type(counter.type,bound.type)) return reject(__LINE__);
        const auto counter_address=lookup(values,counter_load->arguments.front());
        if (counter_address.address.kind!=AddressKind::Region || counter_address.address.offset_symbol ||
            !counter_address.address.offset.exact() || counter_address.address.offset.low!=0 || counter_address.address.sum_member)
            return reject(__LINE__);
        const auto counter_id=counter_address.address.region;
        const auto& cell=incoming.regions.at(counter_id);
        if (cell.kind!=RegionKind::Stack || cell.alive!=Liveness::Live || cell.read_only ||
            !cell.cells.contains(0) || cell.cells.at(0).value.symbol!=counter.symbol) return reject(__LINE__);
        // Evaluate only actual invariant operands and the counter load
        // chain. The generated element field operations are validated
        // structurally below, not executed on a fabricated representative.
        std::set<usize> active,evaluated;
        const auto evaluate=[&](auto&& self,intermediate::Value::ID id)->bool {
            if (!id) return reject(__LINE__);
            const auto* ins=defined(id);
            if (!ins) return values.values.contains(id.index());
            if (evaluated.contains(id.index())) return true;
            if (!active.insert(id.index()).second ||
                (ins->kind!=I::Kind::FieldAddress && ins->kind!=I::Kind::Load &&
                 ins->kind!=I::Kind::Conversion && ins->kind!=I::Kind::Integer)) return reject(__LINE__);
            for (auto arg:ins->arguments) if (!self(self,arg)) return reject(__LINE__);
            instruction(fn,*ins,incoming,values);
            active.erase(id.index());evaluated.insert(id.index());return true;
        };
        for (const auto* offset:{src_offset,dst_offset}) {
            if (!evaluate(evaluate,offset->arguments[0]) || !evaluate(evaluate,offset->arguments[1])) return reject(__LINE__);
            const auto index=lookup(values,offset->arguments[1]);
            if (index.symbol!=counter.symbol) return reject(__LINE__);
        }
        auto source=lookup(values,src_offset->arguments[0]),destination=lookup(values,dst_offset->arguments[0]);
        const auto rebase=[&](Value& pointer) {
            const auto& a=pointer.address;
            if (a.kind!=AddressKind::Region || a.offset_symbol || !a.offset.exact() || a.offset.low!=0 || a.sum_member)
                return reject(__LINE__);
            const auto& r=incoming.regions.at(a.region);
            // Integral family relocation needs the actual allocation-base
            // designation, not an already-bound element alias. In
            // particular, a stale element generation cannot be stripped to
            // raw backing by the family recognizer.
            if (integral_move && (r.placement_object || r.backing || a.scalar_lifetime || a.prefix_origin)) return reject(__LINE__);
            if (r.placement_object && r.backing && !r.parent) {
                const auto& backing=incoming.regions.at(r.backing);
                const auto live=backing.object_regions.find(0);
                if (r.alive!=Liveness::Live || r.backing_offset!=0 || !same_object_type(r.object_type,type) ||
                    live==backing.object_regions.end() || live->second!=a.region) return reject(__LINE__);
                pointer.address={AddressKind::Region,r.backing,{0,0}};
            }
            return true;
        };
        if (!rebase(source) || !rebase(destination) || source.address.region==destination.address.region) return reject(__LINE__);
        const auto src=source.address.region,dst=destination.address.region;
        if (integral_move) {
            // Every header load contributing to the bound (including an
            // address-producing pointer load) must read invariant storage.
            // A literal/existing SSA value has no repeated memory dependency.
            std::set<usize> visited;
            const auto stable=[&](auto&& self,intermediate::Value::ID id,usize depth)->bool {
                if (!id || depth>=64) return reject(__LINE__);
                const auto found=std::find_if(head.instructions.begin(),head.instructions.end(),
                    [&](const auto& ins){return ins.result==id;});
                if (found==head.instructions.end()) return values.values.contains(id.index());
                if (!visited.insert(id.index()).second) return true;
                if (found->kind==I::Kind::Load) {
                    if (found->arguments.size()!=1) return reject(__LINE__);
                    const auto address=lookup(values,found->arguments.front()).address;
                    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
                        !address.offset.exact()) return reject(__LINE__);
                    auto physical=address.region;
                    for (usize level=0;level<64;++level) {
                        if (physical==src || physical==dst || physical==counter_id) return reject(__LINE__);
                        const auto& r=incoming.regions.at(physical);
                        if (!r.parent && !r.backing) break;
                        physical=r.parent?r.parent:r.backing;
                        if (level==63) return reject(__LINE__);
                    }
                } else if (found->kind!=I::Kind::FieldAddress && found->kind!=I::Kind::Integer)
                    return reject(__LINE__);
                for (auto arg:found->arguments) if (!self(self,arg,depth+1)) return reject(__LINE__);
                return true;
            };
            if (!stable(stable,cmp.arguments[1],0)) return reject(__LINE__);
        }
        auto& old=incoming.regions.at(src);auto& fresh=incoming.regions.at(dst);
        const bool incoming_source=old.kind==RegionKind::Parameter && old.parameter && incoming.infer_requirements &&
            !old.parent && !old.backing && (!old.object_type.class_type || same_object_type(old.object_type,type));
        const auto valid=[&](const Region& region) {
            return !region.parent && !region.backing && !region.read_only && !region.discarded_range &&
                !region.foreign_consumed && !region.declared_bytes && (integral_move || !region.typed_prefix) && !region.retired_typed_prefix &&
                region.alive!=Liveness::Dead && region.nullness!=Nullness::Null;
        };
        if (!valid(old) || !valid(fresh) ||
            (!incoming_source && (old.kind!=RegionKind::Resource || old.alive!=Liveness::Live || old.nullness!=Nullness::NonNull)) ||
            fresh.kind!=RegionKind::Resource || fresh.alive!=Liveness::Live || fresh.nullness!=Nullness::NonNull ||
            fresh.has_objects() || !fresh.ended_objects.empty() || !fresh.symbolic_cells.empty()) return reject(__LINE__);
        const auto aligned=proved_alignment(incoming,fresh);
        if (!aligned || *aligned<*alignment) return reject(__LINE__);
        if (!counted_extent_fits(incoming,fresh,*count,*stride)) {
            bool inferred=false;
            // The actual allocation may have been sized as capacity * stride.
            // Infer precisely count<=capacity, never a record invariant.
            if (incoming.infer_requirements && fresh.extent_symbol) {
                for (const auto& [id,product]:incoming.symbols) {
                    if (!product.numeric_origin || !product.numeric_origin->no_wrap ||
                        product.numeric_origin->operation!=K::punc_star ||
                        !incoming.proves_order(id,fresh.extent_symbol,false)) continue;
                    const auto enough=[&](Id elements,Id width) {
                        const auto found=incoming.intervals.find(width);
                        const auto capacity=affine_symbol(incoming,elements);
                        return found!=incoming.intervals.end() && found->second.exact() && found->second.low==*stride &&
                            capacity && (affine_order(incoming,*count,*capacity) ||
                                infer_affine_at_most(incoming,*count,*capacity,bound.type,head.terminator.span));
                    };
                    if (enough(product.numeric_origin->left,product.numeric_origin->right) ||
                        enough(product.numeric_origin->right,product.numeric_origin->left)) {inferred=true;break;}
                }
            }
            if (!inferred) return reject(__LINE__);
        }
        // Verify all scalar field transfers and the actual counter increment.
        std::set<usize> moved;
        const I* increase{};const I* counter_store{};
        for (usize pos=0;pos<body.instructions.size();++pos) {
            const auto& ins=body.instructions[pos];
            if (ins.kind==I::Kind::Binary) {
                if (increase || ins.operation!=K::punc_plus || ins.arguments.size()!=2 || pos<discard->before_instruction ||
                    !same_object_type(ins.type,counter.type) ||
                    !evaluate(evaluate,ins.arguments[0]) || !evaluate(evaluate,ins.arguments[1])) return reject(__LINE__);
                if (lookup(values,ins.arguments[0]).symbol!=counter.symbol ||
                    !incoming.interval(lookup(values,ins.arguments[1])).exact() ||
                    incoming.interval(lookup(values,ins.arguments[1])).low!=1) return reject(__LINE__);
                increase=&ins;accounted.insert(pos);mark(mark,ins.arguments[0]);mark(mark,ins.arguments[1]);continue;
            }
            if (ins.kind!=I::Kind::Store) continue;
            if (ins.arguments.size()!=2) return reject(__LINE__);
            if (increase && ins.arguments[1]==increase->result) {
                if (counter_store || !evaluate(evaluate,ins.arguments[0])) return reject(__LINE__);
                const auto address=lookup(values,ins.arguments[0]);
                if (address.address.kind!=AddressKind::Region || address.address.region!=counter_id ||
                    address.address.offset_symbol || !address.address.offset.exact() || address.address.offset.low!=0)
                    return reject(__LINE__);
                counter_store=&ins;accounted.insert(pos);mark(mark,ins.arguments[0]);continue;
            }
            if (type.pointer_depth || integral_move) {
                const auto* read=defined(ins.arguments[1]);
                if (!read || read->kind!=I::Kind::Load || read->arguments.size()!=1 ||
                    strip(ins.arguments[0])!=dst_id || strip(read->arguments[0])!=src_id ||
                    pos<placement->before_instruction || pos>=discard->before_instruction ||
                    defs.at(read->result.index())<relinquish->before_instruction ||
                    !same_object_type(ins.type,type) || !same_object_type(read->type,type) ||
                    !moved.insert(0).second) return reject(__LINE__);
                accounted.insert(pos);mark(mark,ins.arguments[0]);mark(mark,ins.arguments[1]);continue;
            }
            const auto* target=defined(ins.arguments[0]);const auto* read=defined(ins.arguments[1]);
            if (!target || !read || target->kind!=I::Kind::FieldAddress || read->kind!=I::Kind::Load ||
                target->arguments.size()!=1 || read->arguments.size()!=1 || strip(target->arguments[0])!=dst_id ||
                pos<placement->before_instruction || pos>=discard->before_instruction) return reject(__LINE__);
            const auto* origin=defined(read->arguments[0]);
            if (!origin || origin->kind!=I::Kind::FieldAddress || origin->arguments.size()!=1 ||
                strip(origin->arguments[0])!=src_id || origin->field_index!=target->field_index ||
                origin->field_index>=cls->fields.size() || defs.at(read->result.index())<relinquish->before_instruction ||
                defs.at(target->result.index())<placement->before_instruction ||
                !same_object_type(ins.type,cls->fields[origin->field_index].type) ||
                !same_object_type(read->type,cls->fields[origin->field_index].type) ||
                !moved.insert(origin->field_index).second) return reject(__LINE__);
            accounted.insert(pos);mark(mark,ins.arguments[0]);mark(mark,ins.arguments[1]);
        }
        if (!increase || !counter_store || moved.size()!=((type.pointer_depth || integral_move)?1:cls->fields.size()) ||
            accounted.size()!=body.instructions.size()) return reject(__LINE__);
        if (integral_move) {
            // Generated non-failing integral relocation, not a byte copy:
            // actual placement, exact same-index source load/destination
            // store and source relinquish/discard are all accounted above.
            // Base i=0 has [0,n) live and initialized in the old allocation,
            // [0,n) vacant in an independent new allocation. For arbitrary
            // i<n, [0,i) have moved, and this one real generated operation
            // extends the fresh initialized prefix while retiring exactly
            // source[i]. Distinct backing/aligned strides mean no preceding
            // destination or untouched source identity is affected.
            if (incoming_source || incoming.has_children() || incoming.child_first_id ||
                incoming.child_context || !incoming.mutexes.empty() || !incoming.held_mutexes.empty() ||
                !incoming.pending_mutex_acquires.empty() || !incoming.borrowed_native_regions.empty() ||
                !incoming.native_scalar_resources.empty() || !incoming.native_thread_observations.empty() ||
                !incoming.abstract_fields.empty() || !incoming.abstract_distinct.empty()) return reject(__LINE__);
            const auto closed_backing=[&](const Region& r) {
                return r.kind==RegionKind::Resource && r.alive==Liveness::Live && r.nullness==Nullness::NonNull &&
                    r.readable && !r.read_only && !r.parameter && !r.family.empty() && !r.storage_ended &&
                    !r.parent && !r.backing && !r.placement_object && !r.occupant && !r.declared_bytes &&
                    !r.discarded_range && !r.foreign_consumed && !r.borrowed_value && !r.initialization_forgotten &&
                    !r.native_opaque && !r.native_module_lease && !r.class_tail && !r.retired_typed_prefix &&
                    r.retired_prefixes.empty() && r.ended_objects.empty() && r.fields.empty() &&
                    r.object_regions.empty() && r.possible_releases.empty();
            };
            if (!closed_backing(old)) return reject(__LINE__);
            if (!closed_backing(fresh)) return reject(__LINE__);
            if (fresh.owner_frame!=frame.id || fresh.native_exposed || fresh.native_global_publication_blocked)
                return reject(__LINE__);
            if (fresh.typed_prefix || !fresh.objects.empty() || !fresh.scalar_lifetimes.empty() ||
                !fresh.cells.empty() || !fresh.symbolic_cells.empty() || fresh.initialized_all ||
                !fresh.initialized_ranges.empty()) return reject(__LINE__);
            // Placement lowering may insert a non-widening pointer
            // qualification conversion before the generated element offset.
            // Recover only the *actual* already-evaluated mutable original
            // allocation designation. The count helper consumes that proof
            // of write authority; the generated address/load/store remain
            // checked with their actual lowered types. Never manufacture a
            // mutable capability from a read-only pointer slot or reinterpret
            // a previously bound/stale element address as the allocation.
            const auto mutable_origin=[&](intermediate::Value::ID id,const Value& lowered)->std::optional<Value> {
                const auto raw=[&](const Value& value) {
                    const auto& a=value.address;
                    return value.type.pointer_depth==1 && !value.type.reference_access &&
                        a.kind==AddressKind::Region && a.region==lowered.address.region &&
                        a.offset.exact() && a.offset.low==0 && !a.offset_symbol && !a.sum_member &&
                        !a.scalar_lifetime && !a.prefix_origin;
                };
                if (!raw(lowered)) return {};
                auto witness=lowered;
                for (usize depth=0;depth<16;++depth) {
                    const auto* conversion=defined(id);
                    if (!conversion || conversion->kind!=I::Kind::Conversion) {
                        if (!witness.type.mutable_pointee()) return {};
                        return witness;
                    }
                    // Explicit user casts are deliberate, unlike the
                    // compiler-inserted NumericPromotion for placement.
                    if (conversion->conversion==I::ConversionKind::Explicit ||
                        conversion->arguments.size()!=1 || conversion->type!=witness.type ||
                        !same_object_type(conversion->operand_type,conversion->type) ||
                        !conversion->operand_type.permits_pointer_qualification(conversion->type))
                        return {};
                    id=conversion->arguments.front();
                    if (!evaluate(evaluate,id)) return {};
                    const auto original=lookup(values,id);
                    if (original.type!=conversion->operand_type || !raw(original) ||
                        !original.type.permits_pointer_qualification(witness.type)) return {};
                    witness=original;
                }
                return {};
            };
            const auto source_authority=mutable_origin(src_offset->arguments.front(),source);
            const auto destination_authority=mutable_origin(dst_offset->arguments.front(),destination);
            if (!source_authority || !destination_authority) {
                if (trace) std::fprintf(stderr,
                    "PROOF_RELOCATION_TRACE authority source=%d destination=%d lowered_source_mutable=%d lowered_destination_mutable=%d\n",
                    static_cast<int>(source_authority.has_value()),static_cast<int>(destination_authority.has_value()),
                    static_cast<int>(source.type.mutable_pointee()),static_cast<int>(destination.type.mutable_pointee()));
                return reject(__LINE__);
            }
            if (old.native_exposed &&
                (old.owner_frame || old.native_global_publication_blocked || incoming.native_unknown_global_observer ||
                    !internal_source_global(incoming,old.native_global_publication))) return reject(__LINE__);
            const auto old_alignment=proved_alignment(incoming,old);
            if (!old_alignment || *old_alignment<*alignment ||
                !counted_extent_fits(incoming,old,*count,*stride) ||
                !counted_extent_fits(incoming,fresh,*count,*stride)) return reject(__LINE__);
            for (const auto& [id,region]:incoming.regions) if (id!=src && id!=dst) {
                if (region.parent==src || region.backing==src || region.parent==dst || region.backing==dst) return reject(__LINE__);
                if (region.alive!=Liveness::Dead &&
                    (region.kind==RegionKind::Parameter || region.kind==RegionKind::External) &&
                    (!region.cells.empty() || !region.symbolic_cells.empty() || region.has_objects() ||
                        region.initialized_all || !region.initialized_ranges.empty()) &&
                    (!incoming.disjoint.contains(pair(id,src)) || !incoming.disjoint.contains(pair(id,dst)))) return reject(__LINE__);
            }
            // Admit either already-counted lifetimes or a complete exact
            // initialized independent scalar representation. Existing
            // aliases keep their exact generation until the checked
            // retirement, which invalidates every moved source identity.
            if (old.typed_prefix) {
                if (!same_object_type(old.typed_prefix->type,type) ||
                    !affine_equal(incoming,old.typed_prefix->count,*count) ||
                    !affine_equal(incoming,old.typed_prefix->initialized,*count)) return reject(__LINE__);
                if (old.objects.size()!=old.scalar_lifetimes.size()) return reject(__LINE__);
                for (const auto& [offset,object]:old.objects)
                    if (offset<0 || offset%*stride || !same_object_type(object,type) ||
                        !old.scalar_lifetimes.contains(offset) || !old.scalar_lifetimes.at(offset) ||
                        !affine_order(incoming,AffineBound{{},offset / *stride},*count,true)) return reject(__LINE__);
            } else {
                if (old.objects.empty() || old.objects.size()!=old.scalar_lifetimes.size() ||
                    old.objects.size()>4096 || !affine_equal(incoming,AffineBound{{},static_cast<i64>(old.objects.size())},*count))
                    return reject(__LINE__);
                i64 i=0;
                for (const auto& [offset,object]:old.objects) {
                    const auto position=multiply_nonnegative(i++,*stride);
                    const auto cell=old.cells.find(offset);
                    if (!position || offset!=*position || !same_object_type(object,type) ||
                        !old.scalar_lifetimes.contains(offset) || !old.scalar_lifetimes.at(offset) ||
                        (!old.initialized_all && (cell==old.cells.end() || !same_object_type(cell->second.type,type))))
                        return reject(__LINE__);
                }
            }
            // Run the actual first checked address operations and ordinary
            // source read as a concrete base witness, in addition to the
            // universal aligned/initialized extent proof above.
            check_scalar_lifetime(incoming,source,head.terminator.span);
            check_scalar_lifetime(incoming,destination,head.terminator.span);
            const auto actual_source=offset(incoming,*src_offset,source,counter);
            const auto actual_destination=offset(incoming,*dst_offset,destination,counter);
            if (actual_source.address.kind!=AddressKind::Region || actual_source.address.region!=src ||
                actual_source.address.offset_symbol || !actual_source.address.offset.exact() ||
                actual_source.address.offset.low!=0 || actual_destination.address.kind!=AddressKind::Region ||
                actual_destination.address.region!=dst || actual_destination.address.offset_symbol ||
                !actual_destination.address.offset.exact() || actual_destination.address.offset.low!=0) return reject(__LINE__);
            (void)load(incoming,actual_source,type,head.terminator.span);
            // The exact generated store is the source scalar load's value;
            // retain only already-proved exact integral cells at matching
            // offsets. Unknown initialized elements remain unknown values,
            // not uninitialized or fabricated known data.
            std::map<i64,Cell> copied;
            for (const auto& [offset,cell]:old.cells) {
                if (offset<0 || offset%*stride || !same_object_type(cell.type,type) ||
                    !same_object_type(cell.value.type,type) ||
                    !affine_order(incoming,AffineBound{{},offset / *stride},*count,true) ||
                    cell.value.address.kind!=AddressKind::Unknown || cell.value.function ||
                    cell.value.payload || cell.value.record_elements || cell.value.array_elements) return reject(__LINE__);
                copied.emplace(offset,cell);
            }
            // The actual condition is strict i<n and the accounted
            // increment is unsigned +1: n is representable in precisely the
            // counter type, so i+1<=n cannot wrap. Normal exit is verified by
            // re-evaluating the actual false header below.
            thread_access(incoming,src,true,head.terminator.span,true);
            thread_access(incoming,dst,true,head.terminator.span,true);
            auto count_value=bound;
            // Choose the compact semantic representation even for a small
            // exact n: every destination element has the new prefix epoch
            // and its own index, and the original source generations remain
            // invalidated by the full checked retirement.
            count_value.integer_bits.reset();
            typed_prefix_transition(incoming,*destination_authority,count_value,type,true,placement->span,true);
            if (!fresh.typed_prefix || !affine_equal(incoming,fresh.typed_prefix->count,*count)) return reject(__LINE__);
            fresh.typed_prefix->initialized=*count;
            fresh.cells=std::move(copied);
            typed_prefix_transition(incoming,*source_authority,bound,type,false,discard->span,true);
            if (old.has_objects() || !old.scalar_lifetimes.empty()) return reject(__LINE__);
            store(incoming,counter_address,bound,counter.type,head.terminator.span);
            incoming.effects.push_back("relocate live initialized integral prefix by actual same-index move and retire source lifetimes");
            for (const auto& [id,position]:defs) values.values.erase(id);
            if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
                return reject(__LINE__);
            if (can_exit) {
                alternatives.push_back({std::move(no_body),frame,header});
                auto& alternative=alternatives.back();
                if (!run_head(alternative.state,alternative.frame)) return reject(__LINE__);
                alternative.block=exit;
            }
            state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
        }
        if (!old.class_tail) {
            if (!incoming_source || old.class_range_known || old.has_objects() || !old.object_regions.empty()) return reject(__LINE__);
            incoming.require(describe_region(incoming,src)+" requires actual live independent class elements through the relocation count",head.terminator.span);
            old.alive=Liveness::Live;old.nullness=Nullness::NonNull;
            old.class_tail=Region::ClassTail{type,0,incoming.interval(bound),bound.symbol,{},true};
            old.class_range_known=true;
        }
        const auto tail=*old.class_tail;
        const auto end=affine_interval(incoming,tail.end,tail.end_symbol);
        if (!same_object_type(tail.type,type) || !end || !affine_equal(incoming,*count,*end) ||
            (tail.opaque_input && !incoming.infer_requirements)) return reject(__LINE__);
        if (incoming_source) {
            incoming.require("relocation transfers each source element's actual initialized scalar member values and destruction authority",head.terminator.span);
            incoming.disjoint.insert(pair(src,dst));
            for (const auto& [id,other]:incoming.regions) if (id!=src && other.kind==RegionKind::Parameter &&
                (other.parent || record(other.object_type))) incoming.disjoint.insert(pair(src,id));
        }
        // The exact earlier prefix, if any, must contain every element.
        if (tail.first<0 || tail.first>4096) return reject(__LINE__);
        for (i64 index=0;index<tail.first;++index) {
            const auto offset=multiply_nonnegative(index,*stride);
            if (!offset || !old.object_regions.contains(*offset) || !old.objects.contains(*offset)) return reject(__LINE__);
        }
        auto objects=old.object_regions;
        if (objects.size()!=old.objects.size()) return reject(__LINE__);
        for (const auto& [offset,id]:objects) {
            if (offset<0 || offset%*stride || !affine_order(incoming,AffineBound{{},offset / *stride},*count,true))
                return reject(__LINE__);
            auto& element=incoming.regions.at(id);
            if (element.alive!=Liveness::Live || !element.placement_object || element.backing!=src ||
                element.backing_offset!=offset || element.parent || !same_object_type(element.object_type,type) ||
                element.has_objects() || element.declared_bytes || incoming.pending_relinquish.contains(id))
                return reject(__LINE__);
            Value from;from.type=type;++from.type.pointer_depth;from.address={AddressKind::Region,id,{0,0}};
            const auto record_value=load(incoming,from,type,head.terminator.span);
            Region object;object.kind=RegionKind::Stack;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
            object.owner_frame=fresh.owner_frame;object.backing=dst;object.backing_offset=offset;
            object.placement_object=true;object.object_type=type;object.extent=Interval::constant(*stride);object.alignment=alignment;
            const auto new_id=incoming.fresh();incoming.regions.emplace(new_id,std::move(object));
            fresh.objects.emplace(offset,type);fresh.object_regions.emplace(offset,new_id);
            Value to;to.type=type;++to.type.pointer_depth;to.type.set_mutable_pointee(true);
            to.address={AddressKind::Region,new_id,{0,0}};
            store(incoming,to,record_value,type,head.terminator.span);
            element.explicit_end_origin=head.terminator.span;end_stack(incoming,id,head.terminator.span);
            old.object_regions.erase(offset);old.objects.erase(offset);
        }
        fresh.class_tail=tail;fresh.class_range_known=true;fresh.construction_origin=placement->span;
        old.class_tail.reset();old.class_range_known=true;
        old.cells.clear();old.symbolic_cells.clear();old.initialized_all=false;old.initialized_ranges.clear();
        fresh.initialized_all=false;fresh.initialized_ranges.clear();
        store(incoming,counter_address,bound,counter.type,head.terminator.span);
        incoming.effects.push_back("relocate live class range by its actual generated scalar member move; retire old identities");
        for (const auto& [id,position]:defs) values.values.erase(id);
        if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
            return reject(__LINE__);
        if (can_exit) {
            alternatives.push_back({std::move(no_body),frame,header});
            auto& alternative=alternatives.back();
            if (!run_head(alternative.state,alternative.frame)) return reject(__LINE__);
            alternative.block=exit;
        }
        state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
    } catch (const Failure& failure) {
        if (trace) std::fprintf(stderr,"PROOF_RELOCATION_TRACE checked_failure=%s\n",failure.error.message().c_str());
        return reject(__LINE__);
    }
}

} // namespace intermediate::proof
