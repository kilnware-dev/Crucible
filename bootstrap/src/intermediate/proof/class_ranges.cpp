#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"

namespace intermediate::proof {

bool Engine::class_tail_contains(const State& state,const Region& region,i64 offset) const {
    if (!region.class_tail || offset<0) return false;
    const auto& tail=*region.class_tail;
    const auto stride=size(tail.type);
    if (!stride || *stride<=0 || offset%*stride) return false;
    const auto index=offset / *stride;
    if (index<tail.first || index==std::numeric_limits<i64>::max()) return false;
    auto end=tail.end;
    if (tail.end_symbol) if (auto found=state.intervals.find(tail.end_symbol);found!=state.intervals.end()) end=found->second;
    return (end.low_known && end.low>index) ||
        (tail.end_symbol && proven_integer_at_least(state,tail.end_symbol,index+1));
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
        Value prototype=tail.prototype;
        prototype.record_elements=std::make_shared<std::map<usize,Value>>();
        for (const auto& [slot,value]:*tail.prototype.record_elements)
            prototype.record_elements->emplace(slot,state.remember(value));
        store(state,receiver,prototype,tail.type,span);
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
    if (!cls || !record(type) || !stride || *stride<=0 || !alignment ||
        std::any_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field){return !scalar(field.type);}))
        return {};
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
        Value value=*initial;value.record_elements=std::make_shared<std::map<usize,Value>>();
        for (const auto& [slot,member]:*initial->record_elements)
            value.record_elements->emplace(slot,probe.remember(member));
        store(probe,receiver,value,type,span);
    }
    if (method) {
        auto actual=receiver;actual.type=method->parameters.front().type;
        auto outcomes=invoke(*method,std::move(probe),{actual},0,span);
        if (outcomes.size()!=1 || outcomes.front().terminated) return {};
        probe=std::move(outcomes.front().state);
    }
    if (!probe.pending_relinquish.empty() || probe.has_children() || probe.child_first_id ||
        !probe.abstract_fields.empty() || !probe.global_slots.empty()) return {};
    for (const auto& [region_id,region]:probe.regions) {
        if (region.kind==RegionKind::Resource || region.kind==RegionKind::External ||
            region.kind==RegionKind::Parameter || region.kind==RegionKind::Global ||
            region.declared_bytes || region.has_objects()) return {};
        if (region.kind==RegionKind::Stack && region.alive==Liveness::Live && region_id!=id && region.parent!=id)
            return {};
    }
    if (probe.regions.at(id).alive!=Liveness::Live || probe.regions.at(id).fields.size()!=cls->fields.size()) return {};
    for (const auto& [slot,member]:probe.regions.at(id).fields)
        if (probe.regions.at(member).alive!=Liveness::Live || probe.regions.at(member).has_objects()) return {};
    if (initial) return *initial; // destructor body proved for this exact initialized value
    const auto value=load(probe,receiver,type,span);
    if (!value.record_elements || value.record_elements->size()!=cls->fields.size()) return {};
    Value prototype;prototype.type=type;prototype.record_elements=std::make_shared<std::map<usize,Value>>();
    for (const auto& [slot,member]:*value.record_elements) {
        Value exact;exact.type=member.type;exact.range=probe.interval(member);
        if (member.type.pointer_depth) {
            if (member.address.kind!=AddressKind::Null) return {};
            exact.address.kind=AddressKind::Null;
        } else {
            if (!exact.range.exact() && !member.integer_bits && !member.float_bits) return {};
            exact.integer_bits=member.integer_bits;exact.float_bits=member.float_bits;
        }
        prototype.record_elements->emplace(slot,std::move(exact));
    }
    return prototype;
}

// A narrow induction over a complete, straight-line placement/destruction
// iteration. The actual native loop remains untouched; proof metadata
// compresses only identical default class states and their lifetime debt.
bool Engine::summarize_class_lifetime_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id,std::vector<LoopExit>& alternatives) {
    if (state.has_children() || state.child_first_id || !state.pending_relinquish.empty()) return false;
    using End=Function::LifetimeEnd::Kind;
    const auto header=block_id;
    const auto& head=fn.blocks.at(header.index());
    if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return false;
    const auto& compare_ins=head.instructions.back();
    const bool begin=compare_ins.operation==K::punc_lchevron;
    if (compare_ins.kind!=I::Kind::Binary || compare_ins.result!=head.terminator.condition ||
        (!begin && compare_ins.operation!=K::punc_rchevron) || compare_ins.arguments.size()!=2) return false;
    const auto body_id=head.terminator.target,exit=head.terminator.alternate_target;
    if (!body_id || body_id==header || !exit || exit==header || body_id==exit) return false;
    const auto& body=fn.blocks.at(body_id.index());
    if (body.terminator.kind!=Term::Kind::Branch || body.terminator.target!=header) return false;
    std::set<usize> body_defs;
    for (const auto& ins:body.instructions) if (ins.result) body_defs.insert(ins.result.index());
    const auto body_value=[&](intermediate::Value::ID id){return id && body_defs.contains(id.index());};
    for (const auto& block:fn.blocks) if (block.id!=body_id) {
        if (block.id!=header && ((block.terminator.kind==Term::Kind::Branch || block.terminator.kind==Term::Kind::ConditionalBranch) &&
            (block.terminator.target==body_id || block.terminator.alternate_target==body_id))) return false;
        if (body_value(block.terminator.condition) || body_value(block.terminator.value)) return false;
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return false;
    }
    const Function::LifetimeTransition* placement{};
    for (const auto& event:fn.lifetime_transitions) {
        if (event.block==header || (event.block!=body_id && (body_value(event.address)||body_value(event.count)))) return false;
        if (event.block!=body_id) continue;
        if (event.before_instruction>body.instructions.size() || !begin || placement || !event.begin || event.count || !record(event.type)) return false;
        placement=&event;
    }
    std::vector<const Function::LifetimeEnd*> endings;
    for (const auto& event:fn.lifetime_ends) {
        if (event.block==header || (event.block!=body_id && body_value(event.address))) return false;
        if (event.block!=body_id) continue;
        if (begin || event.before_instruction>body.instructions.size()) return false;
        endings.push_back(&event);
    }
    if (begin!=bool(placement) || (!begin && endings.empty())) return false;
    const I* counter_load{};const I* bound_load{};
    for (const auto& ins:head.instructions) {
        if (ins.kind==I::Kind::Binary && &ins!=&compare_ins) return false;
        if (ins.result==compare_ins.arguments[0] && ins.kind==I::Kind::Load) counter_load=&ins;
        if (ins.result==compare_ins.arguments[1] && ins.kind==I::Kind::Load) bound_load=&ins;
    }
    if (!counter_load || counter_load->arguments.size()!=1 || !bound_load || bound_load->arguments.size()!=1)
        return false;
    try {
        State incoming=state;Frame values=frame;
        const auto run_head=[&](State& path,Frame& environment) {
            for (const auto& ins:head.instructions) {
                if (ins.kind!=I::Kind::FieldAddress && ins.kind!=I::Kind::Load && ins.kind!=I::Kind::Integer &&
                    ins.kind!=I::Kind::Binary) return false;
                instruction(fn,ins,path,environment);
            }
            return true;
        };
        if (!run_head(incoming,values)) return false;
        const auto condition=lookup(values,head.terminator.condition);
        auto no_body=incoming;
        const bool can_exit=assume(no_body,condition,false,head.terminator.span);
        if (!assume(incoming,condition,true,head.terminator.span)) return false;
        const auto counter_address=lookup(values,counter_load->arguments.front());
        if (counter_address.address.kind!=AddressKind::Region || counter_address.address.offset_symbol ||
            !counter_address.address.offset.exact() || counter_address.address.offset.low!=0 || counter_address.address.sum_member)
            return false;
        const auto counter_id=counter_address.address.region;
        const auto bound_address=lookup(values,bound_load->arguments.front());
        if (bound_address.address.kind!=AddressKind::Region || bound_address.address.offset_symbol ||
            !bound_address.address.offset.exact() || bound_address.address.offset.low!=0 || bound_address.address.sum_member ||
            bound_address.address.region==counter_id) return false;
        const auto& bound_cell=incoming.regions.at(bound_address.address.region);
        if (bound_cell.kind!=RegionKind::Stack || bound_cell.alive!=Liveness::Live || !bound_cell.cells.contains(0))
            return false;
        const auto& cell=incoming.regions.at(counter_id);
        const auto counter=lookup(values,compare_ins.arguments[0]),bound=lookup(values,compare_ins.arguments[1]);
        const auto counter_range=incoming.interval(counter),bound_range=incoming.interval(bound);
        if (cell.kind!=RegionKind::Stack || cell.alive!=Liveness::Live || cell.read_only ||
            !cell.cells.contains(0) || cell.cells.at(0).value.symbol!=counter.symbol ||
            !integer_width(builtin(counter.type),program.target_layout.pointer_size) ||
            signed_integer_kind(builtin(counter.type)) || !same_object_type(counter.type,bound.type) ||
            !counter_range.low_known || counter_range.low<0 || !bound_range.low_known || bound_range.low<0)
            return false;
        if (begin && (!counter_range.exact() || (bound_range.high_known && bound_range.high<=64))) return false;
        // A representative exact index is used only to identify the body
        // wiring. The proof of the complete extent is independent of it.
        State iteration=incoming;Frame iteration_frame=values;
        Value current=counter;
        if (!begin) {
            if (counter_range.low==0) return false;
            current=Value{};current.type=counter.type;current.range=Interval::constant(counter_range.low);
            current=iteration.remember(current);
            iteration.regions.at(counter_id).cells.at(0).value=current;
        }
        const I* object_offset{};const I* method_call{};const I* increment{};const I* counter_store{};
        usize method_position=body.instructions.size(),offset_position=body.instructions.size();
        Value base,index_value,object_pointer;
        const auto same_value=[&](const Value& a,const Value& b) {
            return a.symbol && a.symbol==b.symbol;
        };
        for (usize position=0;position<body.instructions.size();++position) {
            const auto& ins=body.instructions[position];
            switch (ins.kind) {
            case I::Kind::FieldAddress:case I::Kind::Load:case I::Kind::Integer:
                instruction(fn,ins,iteration,iteration_frame);break;
            case I::Kind::Conversion:
                if (!ins.type.pointer_depth || !ins.operand_type.pointer_depth) return false;
                instruction(fn,ins,iteration,iteration_frame);break;
            case I::Kind::Binary: {
                if (increment || ins.operation!=(begin?K::punc_plus:K::punc_minus) || ins.arguments.size()!=2 ||
                    !same_object_type(ins.type,counter.type)) return false;
                const auto left=lookup(iteration_frame,ins.arguments[0]),right=lookup(iteration_frame,ins.arguments[1]);
                if (!same_value(left,current) || !iteration.interval(right).exact() || iteration.interval(right).low!=1)
                    return false;
                increment=&ins;instruction(fn,ins,iteration,iteration_frame);break;
            }
            case I::Kind::Store: {
                if (counter_store || !increment || ins.arguments.size()!=2 || ins.arguments[1]!=increment->result) return false;
                const auto address=lookup(iteration_frame,ins.arguments[0]);
                if (address.address.kind!=AddressKind::Region || address.address.region!=counter_id ||
                    address.address.offset_symbol || !address.address.offset.exact() || address.address.offset.low!=0)
                    return false;
                counter_store=&ins;instruction(fn,ins,iteration,iteration_frame);break;
            }
            case I::Kind::PointerOffset: {
                if (object_offset || ins.arguments.size()!=2 || !record(ins.operand_type) ||
                    (!begin && !counter_store) || (begin && counter_store)) return false;
                base=lookup(iteration_frame,ins.arguments[0]);index_value=lookup(iteration_frame,ins.arguments[1]);
                const auto expected=begin?current:lookup(iteration_frame,increment->result);
                if (!same_value(index_value,expected) || base.address.kind!=AddressKind::Region || base.address.offset_symbol ||
                    !base.address.offset.exact() || base.address.offset.low!=0 || base.address.sum_member)
                    return false;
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
                        return false;
                    base.address={AddressKind::Region,designated.backing,{0,0}};
                }
                const auto stride=size(ins.operand_type);
                const auto index=iteration.interval(index_value);
                if (!stride || !index.exact()) return false;
                const auto byte_offset=multiply_nonnegative(index.low,*stride);
                if (!byte_offset) return false;
                object_pointer=base;object_pointer.type=ins.type;object_pointer.address.offset=Interval::constant(*byte_offset);
                object_pointer=iteration.remember(object_pointer);assign(iteration_frame,ins.result,object_pointer);
                object_offset=&ins;offset_position=position;break;
            }
            case I::Kind::Call: {
                if (method_call || !object_offset || ins.arguments.size()!=1 ||
                    builtin(ins.type)!=K::kw_void || ins.result) return false;
                const auto receiver=lookup(iteration_frame,ins.arguments.front());
                if (receiver.address.kind!=AddressKind::Region || receiver.address.region!=object_pointer.address.region ||
                    receiver.address.offset!=object_pointer.address.offset || receiver.address.offset_symbol)
                    return false;
                if (begin && (placement->before_instruction!=position || placement->address!=ins.arguments.front()))
                    return false;
                method_call=&ins;method_position=position;break; // actual body checked in isolated representative
            }
            default:return false;
            }
        }
        if (!object_offset || !counter_store || !increment || (begin && !method_call)) return false;
        const auto type=object_offset->operand_type;
        const auto stride=size(type),alignment=native_alignment(type);
        const auto* cls=program.find(type.class_type);
        if (!stride || *stride<=0 || !alignment || *alignment<=0 || *stride%*alignment ||
            !cls || (begin && !same_object_type(placement->type,type))) return false;
        const auto backing=base.address.region;
        auto& root=incoming.regions.at(backing);
        if (root.kind!=RegionKind::Resource || root.alive!=Liveness::Live || root.nullness!=Nullness::NonNull ||
            root.read_only || root.discarded_range || root.foreign_consumed || root.declared_bytes || root.typed_prefix ||
            root.retired_typed_prefix || root.parent || root.backing) return false;
        for (auto origin:{counter_id,bound_address.address.region})
            for (auto ancestor=origin;ancestor;) {
                if (ancestor==backing) return false;
                const auto& region=incoming.regions.at(ancestor);
                ancestor=region.backing?region.backing:region.parent;
            }
        const auto* method=method_call?program.find(method_call->callee):nullptr;
        if (method_call && !method) return false;
        if (begin) {
            const auto first=counter_range.low;
            const auto first_byte=multiply_nonnegative(first,*stride);
            const auto known_alignment=proved_alignment(incoming,root);
            const auto affine_count=affine_value(incoming,bound);
            if (!first_byte || root.class_tail || !known_alignment || *known_alignment<*alignment ||
                !affine_count || !counted_extent_fits(incoming,root,*affine_count,*stride)) return false;
            for (const auto& [offset,object_type]:root.objects) {
                const auto end=add(offset,size(object_type).value_or(0));
                if (!end || *end>*first_byte) return false;
            }
            if (!root.ended_objects.empty() || !root.symbolic_cells.empty()) return false;
            auto prototype=uniform_class_probe(method,type,nullptr,placement->span);
            if (!prototype) return false;
            root.class_tail=Region::ClassTail{type,first,bound_range,bound.symbol,std::move(*prototype)};
            root.construction_origin=placement->span;root.initialized_all=false;root.initialized_ranges.clear();
            for (auto at=root.cells.begin();at!=root.cells.end();) {
                const auto end=add(at->first,size(at->second.type).value_or(0));
                if (!end || *end>*first_byte) at=root.cells.erase(at);else ++at;
            }
            store(incoming,counter_address,bound,counter.type,head.terminator.span);
            incoming.effects.push_back("prove homogeneous class constructors and live range to loop bound");
            // Body SSA cannot escape. Recompute the final header so its
            // values designate the actual post-loop state.
            for (auto id:body_defs) values.values.erase(id);
            if (!run_head(incoming,values) || !assume(incoming,lookup(values,head.terminator.condition),false,head.terminator.span))
                return false;
            if (can_exit) alternatives.push_back({std::move(no_body),frame,header}); // see false-entry handling below
            if (can_exit) {
                // Use the original evaluated header, not a second summary
                // attempt on the already false path.
                auto& alternative=alternatives.back();
                if (!run_head(alternative.state,alternative.frame)) return false;
                alternative.block=exit;
            }
            state=std::move(incoming);frame=std::move(values);block_id=exit;return true;
        }
        if (!root.class_tail || !same_object_type(root.class_tail->type,type)) return false;
        const auto tail=*root.class_tail;
        const bool same_end=(counter.symbol && tail.end_symbol && incoming.proves_order(counter.symbol,tail.end_symbol,false) &&
            incoming.proves_order(tail.end_symbol,counter.symbol,false)) || (counter_range.exact() && tail.end.exact() && counter_range.low==tail.end.low);
        if (!same_end || !bound_range.high_known || bound_range.high>tail.first || counter_range.low<=tail.first)
            return false;
        // Require the precise emitted complete-object lifetime endpoints.
        bool relinquished=false,checked=false,discarded=false;
        std::set<usize> members;
        for (const auto* event:endings) {
            if (event->address!=object_offset->result || event->before_instruction<=offset_position || discarded) return false;
            if (event->kind==End::IndirectRelinquish && !relinquished && event->before_instruction<=method_position) relinquished=true;
            else if (event->kind==End::CheckDestroy && relinquished && !checked && method_call &&
                event->before_instruction==method_position) checked=true;
            else if (event->kind==End::DestroyMember && checked && event->before_instruction>method_position &&
                event->member_index<cls->fields.size() && scalar(cls->fields[event->member_index].type)) {
                if (!members.insert(event->member_index).second) return false;
            } else if (event->kind==End::Discard && relinquished && (!method_call || event->before_instruction>method_position)) discarded=true;
            else return false;
        }
        if (!relinquished || !discarded || (method_call && !checked) ||
            members.size()!=cls->fields.size()) return false;
        if (!uniform_class_probe(method,type,&tail.prototype,head.terminator.span)) return false;
        const auto expected=preservation_value(incoming,tail.prototype);
        if (!expected) return false;
        const auto first_byte=multiply_nonnegative(tail.first,*stride);
        if (!first_byte) return false;
        // Materialized elements may have escaped as ordinary aliases. Only
        // untouched default values are summarized; retire each real identity.
        std::vector<i64> retire;
        const auto no_debt=[&](auto&& self,Id id)->bool {
            const auto& object=incoming.regions.at(id);
            if (object.alive!=Liveness::Live || object.declared_bytes || object.has_objects() ||
                incoming.pending_relinquish.contains(id) || object.discarded_range) return false;
            for (const auto& [slot,child]:object.fields)
                if (incoming.regions.at(child).parent!=id || !self(self,child)) return false;
            return true;
        };
        for (const auto& [offset,id]:root.object_regions) if (offset>=*first_byte) {
            if (!class_tail_contains(incoming,root,offset) || !no_debt(no_debt,id)) return false;
            const auto& object=incoming.regions.at(id);
            if (!object.placement_object || object.backing!=backing || object.backing_offset!=offset ||
                !same_object_type(object.object_type,type)) return false;
            Value receiver;receiver.type=type;++receiver.type.pointer_depth;receiver.address={AddressKind::Region,id,{0,0}};
            const auto actual=preservation_value(incoming,load(incoming,receiver,type,head.terminator.span));
            if (!actual || *actual!=*expected) return false;
            retire.push_back(offset);
        }
        for (auto offset:retire) {
            const auto id=root.object_regions.at(offset);
            incoming.regions.at(id).explicit_end_origin=head.terminator.span;
            end_stack(incoming,id,head.terminator.span);
            root.object_regions.erase(offset);root.objects.erase(offset);
        }
        root.class_tail.reset();
        Value shortened;shortened.type=counter.type;shortened.range=Interval::constant(tail.first);
        shortened=incoming.remember(shortened);
        store(incoming,counter_address,shortened,counter.type,head.terminator.span);
        incoming.effects.push_back("prove homogeneous class destruction and discharge summarized range");
        for (auto id:body_defs) values.values.erase(id);
        state=std::move(incoming);frame=std::move(values);frame.visits[header.index()]=0;block_id=header;
        return true;
    } catch (const Failure&) {return false;}
}
} // namespace intermediate::proof
