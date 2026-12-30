#include "intermediate/proof/engine.hpp"

#include <charconv>
#include <limits>

namespace intermediate::proof {
namespace {
std::optional<i64> integer(std::string_view text) {
    i64 value{};
    auto [end,error] = std::from_chars(text.data(), text.data()+text.size(),value);
    if (error == std::errc{} && end == text.data()+text.size()) return value;
    return {};
}
}

void Engine::instruction(const Function& fn, const I& ins, State& state, Frame& frame) {
    const auto arg = [&](usize i){return lookup(frame,ins.arguments.at(i));};
    const auto put = [&](Value v){assign(frame,ins.result,std::move(v));};
    Value out;
    out.type=ins.type;
    out.range=numeric_type_range(ins.type);
    switch (ins.kind) {
    case I::Kind::Parameter: {
        auto value=frame.arguments.at(ins.parameter_index);
        value.type=ins.type;
        put(std::move(value)); return;
    }
    case I::Kind::Integer:
        if (auto parsed=integer(ins.integer)) {
            const auto r=out.range;
            if ((!r.low_known || *parsed>=r.low) && (!r.high_known || *parsed<=r.high))
                out.range=Interval::constant(*parsed);
        }
        put(state.remember(out)); return;
    case I::Kind::Boolean:
        out.range=Interval::constant(ins.boolean);
        put(state.remember(out)); return;
    case I::Kind::NullPointer:
        out.address.kind=AddressKind::Null;
        put(state.remember(out)); return;
    case I::Kind::ZeroInitialize: {
        if (ins.type.pointer_depth) out.address.kind=AddressKind::Null;
        else {
            const auto* cls=program.find(ins.type.class_type);
            if (!scalar(ins.type) && (!cls || !cls->array_element.class_type || !scalar(cls->array_element)))
                fail(ins.span,"zero initialization of this aggregate has no state model");
            out.range=Interval::constant(0);
        }
        put(state.remember(out)); return;
    }
    case I::Kind::SizeOf:
        if (auto width=size(ins.operand_type)) out.range=Interval::constant(*width);
        put(state.remember(out)); return;
    case I::Kind::Allocate: {
        if (auto old=frame.values.find(ins.result.index());old!=frame.values.end() &&
            old->second.address.kind==AddressKind::Region &&
            state.regions.at(old->second.address.region).alive==Liveness::Live)
            fail(ins.span,"allocation site reentered without proving the previous object lifetime ended");
        auto width=size(ins.operand_type);
        const auto* cls=program.find(ins.operand_type.class_type);
        const bool sum=cls && !ins.operand_type.pointer_depth && cls->result_type;
        if (!width && !sum && !record(ins.operand_type)) fail(ins.span,"storage allocation for this object type lacks a lifetime model");
        const auto id=state.fresh();
        Region region;
        region.kind=RegionKind::Stack; region.alive=Liveness::Live;
        region.nullness=Nullness::NonNull; region.owner_frame=frame.id;
        // A sum occupies an opaque semantic slot. Its internal bytes cannot
        // be offset or reinterpreted in this analysis.
        region.extent=Interval::constant(width.value_or(0));
        region.object_type=ins.operand_type;
        state.regions.emplace(id,std::move(region));
        out.address={AddressKind::Region,id,{0,0}};
        put(state.remember(out)); return;
    }
    case I::Kind::Load: {
        const auto pointer=arg(0);
        if (pointer.address.sum_member) {
            auto& storage=state.regions.at(pointer.address.region);
            if (storage.alive!=Liveness::Live || pointer.address.sum_generation!=storage.sum_generation ||
                !storage.cells.contains(0) || !storage.cells.at(0).value.alternative)
                fail(ins.span,"tagged-union member pointer has an invalidated lifetime");
            const auto& sum=storage.cells.at(0).value;
            if (*pointer.address.sum_member==0) {
                if (builtin(ins.type)!=K::kw_u32 && builtin(ins.type)!=K::kw_i32)
                    fail(ins.span,"tag access requires its actual tag type");
                out.range=Interval::constant(static_cast<i64>(*sum.alternative));
                put(state.remember(out)); return;
            }
            if (*pointer.address.sum_member!=*sum.alternative+1 || !sum.payload ||
                !same_object_type(sum.payload->type,ins.type))
                fail(ins.span,"tagged-union member pointer does not designate the active payload");
            put(*sum.payload);return;
        }
        const auto* cls=program.find(ins.type.class_type);
        if (!ins.type.pointer_depth && cls && cls->result_type) {
            if (pointer.address.kind!=AddressKind::Region || !pointer.address.offset.exact() ||
                pointer.address.offset.low!=0) fail(ins.span,"tagged result load requires intact local storage");
            auto& region=state.regions.at(pointer.address.region);
            if (region.kind!=RegionKind::Stack || region.alive!=Liveness::Live ||
                !same_object_type(region.object_type,ins.type) || !region.cells.contains(0))
                fail(ins.span,"tagged result has no live initialized alternative");
            put(region.cells.at(0).value); return;
        }
        put(load(state,pointer,ins.type,ins.span)); return;
    }
    case I::Kind::Store: {
        const auto pointer=arg(0), value=arg(1);
        if (pointer.address.sum_member) {
            auto& storage=state.regions.at(pointer.address.region);
            if (storage.alive!=Liveness::Live || pointer.address.sum_generation!=storage.sum_generation ||
                !storage.cells.contains(0)) fail(ins.span,"store through invalidated tagged-union member");
            auto& sum=storage.cells.at(0).value;
            if (!sum.alternative || *pointer.address.sum_member!=*sum.alternative+1 || !sum.payload ||
                !same_object_type(sum.payload->type,ins.type))
                fail(ins.span,"store requires the active tagged-union payload");
            sum.payload=std::make_shared<Value>(value);
            return;
        }
        const auto* cls=program.find(ins.type.class_type);
        if (!ins.type.pointer_depth && cls && cls->result_type) {
            if (pointer.address.kind!=AddressKind::Region || !pointer.address.offset.exact() ||
                pointer.address.offset.low!=0 || !value.alternative)
                fail(ins.span,"tagged result store requires an established alternative and local storage");
            auto& region=state.regions.at(pointer.address.region);
            if (region.kind!=RegionKind::Stack || region.alive!=Liveness::Live ||
                !same_object_type(region.object_type,ins.type))
                fail(ins.span,"tagged result store has no live designated object");
            ++region.sum_generation;
            region.cells.insert_or_assign(0,Cell{ins.type,value}); return;
        }
        store(state,pointer,value,ins.type,ins.span); return;
    }
    case I::Kind::Binary: put(binary(state,ins,arg(0),arg(1))); return;
    case I::Kind::Conversion: put(convert(state,ins,arg(0))); return;
    case I::Kind::PointerOffset: put(offset(state,ins,arg(0),arg(1))); return;
    case I::Kind::FieldAddress: {
        const auto* cls=program.find(ins.operand_type.class_type);
        if (cls && cls->result_type) {
            auto pointer=arg(0);
            if (pointer.address.kind!=AddressKind::Region || pointer.address.sum_member ||
                !pointer.address.offset.exact() || pointer.address.offset.low!=0)
                fail(ins.span,"tagged-union field requires its live parent");
            const auto& storage=state.regions.at(pointer.address.region);
            if (storage.kind!=RegionKind::Stack || storage.alive!=Liveness::Live ||
                !same_object_type(storage.object_type,ins.operand_type) || !storage.cells.contains(0))
                fail(ins.span,"tagged-union field requires initialized parent storage");
            const auto& sum=storage.cells.at(0).value;
            if (!sum.alternative || (ins.field_index && ins.field_index!=*sum.alternative+1))
                fail(ins.span,"tagged-union field is not its active alternative");
            pointer.type=ins.type;
            pointer.address.sum_member=ins.field_index;
            pointer.address.sum_generation=storage.sum_generation;
            put(state.remember(pointer)); return;
        }
        if (cls && cls->array_element.class_type && ins.field_index < cls->array_count) {
            I element=ins;
            element.operand_type=cls->array_element;
            Value index;
            index.range=Interval::constant(static_cast<i64>(ins.field_index));
            put(offset(state,element,arg(0),index)); return;
        }
        if (record(ins.operand_type)) {
            auto pointer=arg(0);
            access(state,pointer,ins.operand_type,false,ins.span);
            if (ins.field_index>=cls->fields.size()) fail(ins.span,"field index is not part of this class");
            auto& parent=state.regions.at(pointer.address.region);
            auto it=parent.fields.find(ins.field_index);
            if (it==parent.fields.end()) {
                const auto type=cls->fields.at(ins.field_index).type;
                const auto id=state.fresh();
                Region field; field.kind=RegionKind::Stack; field.alive=Liveness::Live;
                field.nullness=Nullness::NonNull; field.parent=pointer.address.region;
                field.owner_frame=parent.owner_frame; field.object_type=type;
                field.extent=Interval::constant(*size(type));
                state.regions.emplace(id,std::move(field));
                it=parent.fields.emplace(ins.field_index,id).first;
            }
            out.address={AddressKind::Region,it->second,{0,0}};
            put(state.remember(out)); return;
        }
        fail(ins.span,"general field addresses require a proved parent object lifetime and layout");
    }
    case I::Kind::String: {
        const auto id=state.fresh();
        Region region;
        region.kind=RegionKind::Literal; region.alive=Liveness::Live; region.nullness=Nullness::NonNull;
        region.extent=Interval::constant(static_cast<i64>(ins.string_literal.size()+1));
        region.read_only=true; region.initialized_all=true;
        state.regions.emplace(id,std::move(region));
        out.address={AddressKind::Region,id,{0,0}};
        put(state.remember(out)); return;
    }
    case I::Kind::FunctionAddress:
        out.function=ins.callee;
        put(state.remember(out)); return;
    case I::Kind::MakeResult: {
        const auto* cls=program.find(ins.type.class_type);
        if (!cls || !cls->result_type || ins.result_alternative_index>=cls->result_alternatives.size())
            fail(ins.span,"result alternative does not exist");
        const auto type=cls->result_alternatives[ins.result_alternative_index];
        if (!scalar(type) && builtin(type)!=K::kw_void)
            fail(ins.span,"object-valued result requires a constructed payload lifetime");
        out.alternative=ins.result_alternative_index;
        if (!ins.arguments.empty()) out.payload=std::make_shared<Value>(arg(0));
        put(state.remember(out)); return;
    }
    case I::Kind::ResultAlternativeCheck: {
        const auto result=arg(0);
        if (!result.alternative) fail(ins.span,"tagged result has no proven alternative");
        out.range=Interval::constant(*result.alternative==ins.result_alternative_index);
        put(state.remember(out)); return;
    }
    case I::Kind::ResultPayload: {
        const auto result=arg(0);
        if (!result.alternative || *result.alternative!=ins.result_alternative_index || !result.payload)
            fail(ins.span,"result payload access requires the matching live alternative");
        put(*result.payload); return;
    }
    case I::Kind::GlobalAddress:
        fail(ins.span,"global access requires explicit initialization and interference guarantees; not modeled in this slice");
    case I::Kind::IndirectCall: case I::Kind::Call:
        fail(ins.span,"call must be evaluated by the state-transition engine");
    case I::Kind::RegisterDestruction: case I::Kind::FreePayload:
        fail(ins.span,"owning aggregate lifetime transport is not yet modeled");
    case I::Kind::VirtualFunctionAddress:
        fail(ins.span,"virtual dispatch requires a checked set of possible state contracts");
    case I::Kind::Floating: case I::Kind::AlignOf:
        fail(ins.span,"operation is outside the initial proof domain");
    }
    fail(ins.span,"unknown state transition");
}
} // namespace intermediate::proof
