#include "intermediate/proof/engine.hpp"
#include "intermediate/proof/numeric.hpp"
#include "core/integer_literal.hpp"
#include "frontend/narrow_string.hpp"
#include "frontend/wide_string.hpp"
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/ConvertUTF.h>

#include <charconv>
#include <limits>
#include <llvm/ADT/APFloat.h>
#include <llvm/Support/Error.h>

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
        if (const auto width=integer_width(builtin(ins.type),program.target_layout.pointer_size)) {
            auto digits=ins.integer;
            const auto radix=core::normalize_integer_digits(digits);
            const bool negative=!digits.empty() && digits.front()=='-';
            if (negative || (!digits.empty() && digits.front()=='+')) digits.erase(0,1);
            llvm::APInt magnitude;
            if (digits.empty() || llvm::StringRef(digits).getAsInteger(radix,magnitude) || magnitude.getActiveBits()>width)
                fail(ins.span,"invalid checked integer representation");
            auto bits=magnitude.zextOrTrunc(width);
            if (negative) bits=-bits;
            set_exact_integer(out,bits,signed_integer_kind(builtin(ins.type)));
        } else if (auto parsed=integer(ins.integer)) {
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
            if (cls && cls->lambda_closure && record(ins.type)) {
                // Lowering initializes the closure shell, then writes each
                // actual capture. No alias or ownership is created by zero.
                out.record_elements=std::make_shared<std::map<usize,Value>>();
                for (usize index=0;index<cls->fields.size();++index) {
                    Value capture; capture.type=cls->fields[index].type;
                    if (capture.type.pointer_depth) capture.address.kind=AddressKind::Null;
                    else capture.range=Interval::constant(0);
                    out.record_elements->emplace(index,state.remember(std::move(capture)));
                }
            } else if (!scalar(ins.type) && (!cls || !cls->array_element.class_type || !scalar(cls->array_element)))
                fail(ins.span,"zero initialization of this aggregate has no state model");
            if (builtin(ins.type)==K::kw_f32 || builtin(ins.type)==K::kw_f64) out.float_bits=0;
            else out.range=Interval::constant(0);
        }
        put(state.remember(out)); return;
    }
    case I::Kind::SizeOf:
        if (auto width=native_size(ins.operand_type)) out.range=Interval::constant(*width);
        put(state.remember(out)); return;
    case I::Kind::Allocate: {
        if (auto old=frame.values.find(ins.result.index());old!=frame.values.end() &&
            old->second.address.kind==AddressKind::Region &&
            state.regions.at(old->second.address.region).alive==Liveness::Live)
            fail(ins.span,"allocation site reentered without proving the previous object lifetime ended");
        auto width=size(ins.operand_type);
        const auto* cls=program.find(ins.operand_type.class_type);
        const bool sum=cls && !ins.operand_type.pointer_depth && cls->result_type;
        if (!width && !sum && !record(ins.operand_type) && !structured_array(ins.operand_type)) fail(ins.span,"storage allocation for this object type lacks a lifetime model");
        const auto id=state.fresh();
        Region region;
        region.kind=RegionKind::Stack; region.alive=Liveness::Live;
        region.failure_storage=ins.boolean;
        region.storage_frame=ins.boolean?0:frame.id;
        region.nullness=Nullness::NonNull; region.owner_frame=frame.id;
        // A sum occupies an opaque semantic slot. Its internal bytes cannot
        // be offset or reinterpreted in this analysis.
        region.extent=Interval::constant(width.value_or(0));
        region.object_type=ins.operand_type;
        region.alignment=native_alignment(ins.operand_type);
        state.regions.emplace(id,std::move(region));
        out.address={AddressKind::Region,id,{0,0}};
        put(state.remember(out)); return;
    }
    case I::Kind::Load: {
        const auto pointer=arg(0);
        if (pointer.address.kind==AddressKind::Region) thread_access(state,pointer.address.region,false,ins.span);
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
        if (pointer.address.kind==AddressKind::Region) thread_access(state,pointer.address.region,true,ins.span);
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
            auto pointer=field_address(state,arg(0),ins.operand_type,ins.field_index,ins.span);
            pointer.type=ins.type;
            put(std::move(pointer)); return;
        }
        fail(ins.span,"general field addresses require a proved parent object lifetime and layout");
    }
    case I::Kind::String: {
        const auto id=state.fresh();
        Region region;
        region.kind=RegionKind::Literal; region.alive=Liveness::Live; region.nullness=Nullness::NonNull;
        // The native backend lays out decoded code units, not the spelling
        // (quotes, escape sequences and raw-string delimiters are not bytes).
        std::optional<std::string> bytes;
        if (ins.pointer_constant) bytes=ins.pointer_constant->code_units;
        else if (frontend::string_literal_encoding(ins.string_literal)==frontend::StringLiteralEncoding::wide)
            bytes=frontend::decode_wide_string_bytes(ins.string_literal);
        else bytes=frontend::decode_narrow_string(ins.string_literal);
        if (!bytes || ins.type.pointer_depth!=1) fail(ins.span,"string literal encoding lacks a checked native representation");
        auto element=ins.type;element.remove_pointers();
        region.object_type=element;
        const auto add_unit=[&](i64 offset,i64 value) {
            Value unit;unit.type=element;unit.range=Interval::constant(value);
            region.cells.emplace(offset,Cell{element,state.remember(unit)});
        };
        if (builtin(element)==K::kw_wchar && !ins.pointer_constant) {
            llvm::SmallVector<llvm::UTF16,32> utf16;
            if (!llvm::convertUTF8ToUTF16String(*bytes,utf16)) fail(ins.span,"invalid wide literal conversion");
            region.extent=Interval::constant(static_cast<i64>(utf16.size()+1)*2);
            if (utf16.size()<=4096) {
                for (usize index=0;index<utf16.size();++index) add_unit(static_cast<i64>(index)*2,utf16[index]);
                add_unit(static_cast<i64>(utf16.size())*2,0);
            }
        } else if (builtin(element)==K::kw_char) {
            region.extent=Interval::constant(static_cast<i64>(bytes->size()+1));
            const auto nul=bytes->find('\0');
            region.literal_first_nul=static_cast<i64>(nul==std::string::npos?bytes->size():nul);
            if (bytes->size()<=4096) {
                for (usize index=0;index<bytes->size();++index) add_unit(index,static_cast<u08>((*bytes)[index]));
                add_unit(bytes->size(),0);
            }
        } else fail(ins.span,"string literal object type does not match the native encoding");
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
        const auto storage=program.result_storage_type(ins.type,ins.result_alternative_index);
        if (storage!=type) {
            if (ins.arguments.size()!=1) fail(ins.span,"raised alternative lacks its owned payload storage");
            const auto payload=arg(0);
            if (!same_object_type(payload.type,storage) || payload.address.kind!=AddressKind::Region ||
                payload.address.sum_member || payload.address.offset_symbol || !payload.address.offset.exact() || payload.address.offset.low!=0)
                fail(ins.span,"raised alternative requires its exact payload storage");
            const auto& region=state.regions.at(payload.address.region);
            if (!region.failure_storage || region.owner_frame!=frame.id || region.alive!=Liveness::Live ||
                !same_object_type(region.object_type,type)) fail(ins.span,"raised alternative does not own a live payload");
            // Validate initialization of the actual object, not just the fact
            // that storage was reserved by the failure transport ABI.
            (void)load(state,payload,type,ins.span);
        } else if (!scalar(type) && builtin(type)!=K::kw_void) {
            if (!record(type) || ins.arguments.size()!=1 || !arg(0).record_elements || !same_object_type(arg(0).type,type))
                fail(ins.span,"object-valued result requires a constructed payload lifetime");
        }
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
    case I::Kind::GlobalAddress: {
        const auto slot=ins.field_index;
        const bool immutable_zero=!ins.boolean && ins.operation==K::kw_const;
        if (immutable_zero) {
            if (slot>=program.globals.size() || slot<program.named_storage.size() || program.thread_local_slots.contains(slot) ||
                !scalar(ins.operand_type) || ins.operand_type.pointer_depth || ins.operand_type.reference_access ||
                !same_object_type(program.globals[slot],ins.operand_type))
                fail(ins.span,"invalid immutable static zero storage designation");
            auto it=state.global_slots.find(slot);
            if (it==state.global_slots.end()) {
                const auto type=ins.operand_type;const auto id=state.fresh();
                Region region;region.kind=RegionKind::Literal;region.alive=Liveness::Live;
                region.nullness=Nullness::NonNull;region.object_type=type;region.read_only=true;
                region.initialized_all=true;region.extent=Interval::constant(size(type).value_or(0));
                region.alignment=native_alignment(type);
                Value zero;zero.type=type;zero.range=Interval::constant(0);
                if (builtin(type)==K::kw_f32 || builtin(type)==K::kw_f64) zero.float_bits=0;
                if (builtin(type)==K::kw_char) region.literal_first_nul=0;
                region.cells.emplace(0,Cell{type,state.remember(zero)});
                state.regions.emplace(id,std::move(region));
                it=state.global_slots.emplace(slot,id).first;
            } else {
                const auto& region=state.regions.at(it->second);
                if (region.kind!=RegionKind::Literal || !region.read_only || region.alive!=Liveness::Live)
                    fail(ins.span,"immutable static storage identity was invalidated");
            }
            out.address={AddressKind::Region,it->second,{0,0}};
            put(state.remember(std::move(out)));return;
        }
        // The only named immutable literal regions in global_slots are
        // seeded from checked generated native object evidence. Their
        // allocation predates initialization and has no writable interference.
        if (!ins.boolean && slot < program.named_storage.size() && slot < program.globals.size()) {
            const auto& named = program.named_storage[slot];
            if (named.external && !named.native_symbol.empty())
                if (auto actual=state.global_slots.find(slot); actual!=state.global_slots.end()) {
                    const auto& region=state.regions.at(actual->second);
                    if (region.kind==RegionKind::Literal && region.read_only && region.initialized_all &&
                        region.alive==Liveness::Live && same_object_type(region.object_type,ins.operand_type)) {
                        out.address={AddressKind::Region,actual->second,{0,0}};
                        put(state.remember(std::move(out))); return;
                    }
                }
        }
        if (state.child_first_id) fail(ins.span,"child global and thread-local access is outside the initial thread proof slice");
        if (!state.running_program || slot>=program.globals.size())
            fail(ins.span,"global access requires a checked program initialization context");
        if (slot<program.named_storage.size()) {
            const auto& named=program.named_storage[slot];
            if (named.external || !named.import_library.empty() || !named.native_symbol.empty())
                fail(ins.span,"foreign or imported global needs a verified storage and interference contract");
        }
        auto it=state.global_slots.find(slot);
        if (state.independent_library_globals && (ins.boolean || it==state.global_slots.end()))
            fail(ins.span,"independent library entry requires a verified immutable global or a global-state transition contract");
        if (ins.boolean) {
            if (it!=state.global_slots.end())
                fail(ins.span,"program storage initialized again without a new lifetime");
        } else if (it==state.global_slots.end()) {
            // Generated single-thread TLS initialization guards are native
            // zero-initialized booleans. User objects still require their
            // actual initialization transition before any value access.
            if (!(slot>=program.named_storage.size() && program.thread_local_slots.contains(slot) &&
                builtin(ins.operand_type)==K::kw_bool))
                fail(ins.span,"program object is not yet initialized");
        }
        if (it==state.global_slots.end()) {
            const auto type=program.globals[slot];
            if (!same_object_type(type,ins.operand_type) || (!scalar(type) && !record(type) && !size(type) && !structured_array(type)))
                fail(ins.span,"program storage type lacks a supported lifetime model");
            const auto id=state.fresh();
            Region region;region.kind=RegionKind::Global;region.alive=Liveness::Live;
            region.nullness=Nullness::NonNull;region.object_type=type;
            region.extent=Interval::constant(size(type).value_or(0));
            region.alignment=native_alignment(type);
            if (!ins.boolean) {
                Value zero;zero.type=type;zero.range=Interval::constant(0);
                region.cells.emplace(0,Cell{type,state.remember(zero)});
            }
            state.regions.emplace(id,std::move(region));
            it=state.global_slots.emplace(slot,id).first;
        }
        out.address={AddressKind::Region,it->second,{0,0}};
        put(state.remember(std::move(out)));return;
    }
    case I::Kind::IndirectCall: case I::Kind::Call:
        fail(ins.span,"call must be evaluated by the state-transition engine");
    case I::Kind::RegisterDestruction: {
        if (state.child_first_id || state.active_child) fail(ins.span,"concurrent cleanup registration is outside the thread proof slice");
        if (!state.running_program || state.independent_library_globals || ins.boolean || !state.global_slots.contains(ins.field_index) || !ins.callee)
            fail(ins.span,"program destruction needs its established object and supported process cleanup order");
        if (std::any_of(state.global_cleanup.begin(),state.global_cleanup.end(),
            [&](const auto& cleanup){return cleanup.slot==ins.field_index;}))
            fail(ins.span,"program object already registered for destruction");
        state.global_cleanup.push_back({ins.callee,ins.field_index,ins.span});
        return;
    }
    case I::Kind::FreePayload: {
        const auto payload=arg(0);
        if (payload.address.kind!=AddressKind::Region || payload.address.sum_member || payload.address.offset_symbol ||
            !payload.address.offset.exact() || payload.address.offset.low!=0)
            fail(ins.span,"payload release requires its exact base storage");
        auto& region=state.regions.at(payload.address.region);
        if (!region.failure_storage || region.owner_frame!=frame.id || region.failure_released ||
            region.storage_ended || region.alive==Liveness::Unknown || region.parent ||
            state.pending_relinquish.contains(payload.address.region))
            fail(ins.span,"payload release requires owned, unreleased failure storage");
        // A successful explicit relocation has already ended the source
        // object's logical lifetime; its ABI backing is still owned until
        // this compiler-emitted physical release. Never revive that object.
        if (region.declared_bytes || !region.objects.empty())
            undestroyed(ins.span,state,payload.address.region,"payload release leaves constructed lifetimes outstanding");
        region.failure_released=true;
        end_stack(state,payload.address.region,ins.span);
        return;
    }
    case I::Kind::VirtualFunctionAddress:
        fail(ins.span,"virtual dispatch requires a checked set of possible state contracts");
    case I::Kind::Floating: {
        const auto kind=builtin(ins.type);
        if (kind!=K::kw_f32 && kind!=K::kw_f64) fail(ins.span,"floating literal needs an IEEE target type");
        llvm::APFloat number(kind==K::kw_f32?llvm::APFloat::IEEEsingle():llvm::APFloat::IEEEdouble());
        auto parsed=number.convertFromString(ins.integer,llvm::APFloat::rmNearestTiesToEven);
        if (!parsed) {llvm::consumeError(parsed.takeError());fail(ins.span,"invalid floating literal representation");}
        out.float_bits=number.bitcastToAPInt().getZExtValue();
        put(state.remember(out));return;
    }
    case I::Kind::AlignOf:
        if (auto alignment=native_alignment(ins.operand_type)) out.range=Interval::constant(*alignment);
        else fail(ins.span,"alignment is unavailable in the checked native layout");
        put(state.remember(out));return;
    }
    fail(ins.span,"unknown state transition");
}
} // namespace intermediate::proof
