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
    if (receiver_trace) {
        switch (ins.kind) {
        case I::Kind::GlobalAddress:case I::Kind::RegisterDestruction:
        case I::Kind::FunctionAddress:case I::Kind::VirtualFunctionAddress:case I::Kind::IndirectCall:
        case I::Kind::AbstractMemoryAdd:case I::Kind::AbstractMemoryRemove:
        case I::Kind::AbstractFieldRead:case I::Kind::AbstractFieldWrite:
        case I::Kind::FreePayload:case I::Kind::MakeResult:case I::Kind::ResultPayload:
            fail(ins.span,"receiver induction cannot observe global, opaque or lifetime-changing effects");
        case I::Kind::Allocate:
            if (ins.boolean || !scalar(ins.operand_type))
                fail(ins.span,"receiver induction only admits fresh scalar local storage");
            break;
        default:break;
        }
    }

    const auto arg = [&](usize i){return lookup(frame,ins.arguments.at(i));};
    const auto put = [&](Value v){
        if (!state.native_window_callback_loans.empty() && v.symbol && !v.type.pointer_depth && !v.type.reference_access &&
            integer_width(builtin(v.type),program.target_layout.pointer_size) && !v.function && !v.payload && !v.record_elements && !v.array_elements) {
            // Prove retention of source scalar data from actual literals and
            // operations over already retainable scalars. A conversion of
            // native/Cinnabar pointer bits never grants this role, even if a
            // branch has narrowed its numerical interval to a singleton.
            const bool literal=ins.kind==I::Kind::Integer || ins.kind==I::Kind::Boolean || ins.kind==I::Kind::ZeroInitialize ||
                ins.kind==I::Kind::SizeOf || ins.kind==I::Kind::AlignOf;
            const bool derived=(ins.kind==I::Kind::Binary || ins.kind==I::Kind::Conversion) && !ins.arguments.empty() &&
                std::all_of(ins.arguments.begin(),ins.arguments.end(),[&](auto operand) {return native_window_retainable_scalar(state,lookup(frame,operand));});
            if (literal || derived) state.native_window_retainable_scalars.insert(v.symbol);
        }
        assign(frame,ins.result,std::move(v));
    };
    Value out;
    out.type=ins.type;
    out.range=numeric_type_range(ins.type);
    switch (ins.kind) {
    case I::Kind::AbstractMemoryAdd: case I::Kind::AbstractMemoryRemove: {
        if (!fn.abstract_contract || !frame.abstract_observation || ins.field_index>=program.abstract_spaces.size())
            fail(ins.span,"abstract memory effects require an observed native call and a declared space");
        const auto family="abstract memory "+std::string(identifiers.find(program.abstract_spaces[ins.field_index]));
        const auto pointer=arg(0);
        const auto& address=pointer.address;
        if (frame.abstract_aligned_crt_checked) {
            const bool releasing=ins.kind==I::Kind::AbstractMemoryRemove;
            const auto& original=frame.abstract_native_arguments;
            const auto same_value=[&](const Value& first,const Value& second) {
                return first.type==second.type && compare(state,K::punc_equalequal,first,second).value_or(false);
            };
            if (frame.abstract_aligned_crt_transition || releasing!=frame.abstract_aligned_crt_release ||
                family!="abstract memory runtime::aligned_heap" ||
                (releasing && (original.size()!=1 || !same_value(pointer,original[0]))) ||
                (!releasing && (original.size()!=2 || ins.arguments.size()!=3 || !same_value(arg(1),original[0]) || !same_value(arg(2),original[1]))))
                fail(ins.span,"aligned CRT backing transition must use the exact original extent, alignment or released address once");
        }
        if (ins.kind==I::Kind::AbstractMemoryRemove) {
            // Use the ordinary backing-lifetime release rule, scoped by
            // this abstract space's identity rather than a native API name.
            Primitive effect;
            effect.kind=Primitive::Kind::Release;
            effect.family=family;
            effect.address_parameter=0;
            // Match the exact caller slot, not a callee's parameter
            // temporary. This is diagnostic provenance only.
            Id caller_slot{};
            for (const auto& input:frame.abstract_native_arguments)
                if (input.address.kind==AddressKind::Region && input.address.region==address.region &&
                    input.diagnostic_pointer_slot) {
                    if (caller_slot && caller_slot!=input.diagnostic_pointer_slot) {caller_slot={};break;}
                    caller_slot=input.diagnostic_pointer_slot;
                }
            const bool exact=address.kind==AddressKind::Region && !address.sum_member &&
                !address.offset_symbol && address.offset.exact() && address.offset.low==0;
            // A confirmed duplicate release may follow a lost nonnull
            // allocation, or a harmless-to-retire null slot being replaced
            // by an alias. Distinguish those two causes.
            if (exact && state.regions.at(address.region).alive==Liveness::Dead) {
                for (const auto& [id,resource]:state.regions)
                    if (resource.kind==RegionKind::Resource && resource.alive==Liveness::Live &&
                        resource.owner_overwrite_origin.file && resource.owner_overwrite_replacement==address.region)
                        overwritten_resource(frame.abstract_call_site.file?frame.abstract_call_site:ins.span,state,id,
                            "release attempts to free the replacement address again");
                const auto& released=state.regions.at(address.region);
                const auto call=frame.abstract_call_site.file?frame.abstract_call_site:ins.span;
                if (released.alias_assignment_origin.file && caller_slot &&
                    released.alias_assignment_slot==caller_slot && released.first_release_slot &&
                    released.first_release_slot!=caller_slot) {
                    core::Error error{core::ErrorCode::StateProofFailed,call,
                        "release requires a live owned resource; this allocation was already released"};
                    error.add_label(released.alias_assignment_origin,
                        "assignment makes this pointer refer to an allocation already referenced by another pointer");
                    error.add_label(ins.span,"required predicate: release needs a live owned resource");
                    error.add_help("Preserve distinct allocation addresses when swapping, or release a shared allocation only once.");
                    throw Failure(std::move(error));
                }
                if (frame.abstract_call_site.file) {
                    core::Error error{core::ErrorCode::StateProofFailed,call,
                        "release requires a live resource, not a null or dangling address"};
                    error.add_label(ins.span,"required predicate: original owned resource must still be live");
                    error.add_help("Pass the live unreleased base address of an allocation you own; do not release it again after it has been freed.");
                    throw Failure(std::move(error));
                }
            }
            release(state,effect,{pointer},ins.span);
            if (frame.abstract_aligned_crt_checked) frame.abstract_aligned_crt_transition=true;
            if (exact && caller_slot && state.regions.at(address.region).alive==Liveness::Dead)
                state.regions.at(address.region).first_release_slot=caller_slot;
            return;
        }
        if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
            !address.offset.exact() || address.offset.low!=0 ||
            frame.abstract_observation->address.kind!=AddressKind::Region ||
            frame.abstract_observation->address.region!=address.region)
            fail(ins.span,"abstract memory addition requires the fresh observed native address");
        auto& region=state.regions.at(address.region);
        if (region.kind!=RegionKind::External || region.owner_frame!=frame.id ||
            region.alive!=Liveness::Unknown || region.nullness!=Nullness::NonNull || region.all_ones_address.value_or(false))
            fail(ins.span,"abstract memory addition requires a fresh non-null observed address");
        const auto extent_value=arg(1);
        const auto extent=state.interval(extent_value);
        if (!extent.low_known || extent.low<0)
            fail(ins.span,"abstract memory extent is not a proved nonnegative byte count");
        // Establish only backing bytes and a release obligation. Neither
        // typed lifetimes nor initialized contents are created implicitly.
        region.kind=RegionKind::Resource;
        region.family=family;
        region.alive=Liveness::Live;
        region.extent=extent;
        region.extent_symbol=extent_value.symbol;
        region.read_only=!pointer.type.mutable_pointee();
        region.alignment=1;
        if (ins.arguments.size()==3) {
            const auto requested=arg(2);
            if (!positive_power_of_two(state,requested,builtin(requested.type),program.target_layout.pointer_size))
                fail(ins.span,"abstract memory alignment must be proved a positive power of two");
            region.alignment=lower_power_of_two_alignment(state.interval(requested));
            region.alignment_symbol=requested.symbol;
        }
        if (frame.abstract_aligned_crt_checked) frame.abstract_aligned_crt_transition=true;
        state.effects.push_back("add backing storage to "+family);
        return;
    }
    case I::Kind::AbstractFieldRead: case I::Kind::AbstractFieldWrite: {
        if (!fn.abstract_contract || ins.field_index >= program.abstract_fields.size())
            fail(ins.span,"abstract field is outside a native abstract contract");
        const auto& field = program.abstract_fields[ins.field_index];
        const auto receiver = arg(0);
        const auto& address = receiver.address;
        if (receiver.type.class_type != field.owner || receiver.type.pointer_depth != 1 ||
            address.kind != AddressKind::Region || address.sum_member || address.offset_symbol ||
            !address.offset.exact() || address.offset.low != 0)
            fail(ins.span,"abstract field requires an exact opaque handle identity");
        const auto& region = state.regions.at(address.region);
        if (region.kind != RegionKind::External || region.alive == Liveness::Dead ||
            region.nullness != Nullness::NonNull)
            fail(ins.span,"abstract field requires a proved non-null opaque handle, not host storage");
        const auto key = std::pair{address.region, ins.field_index};
        if (ins.kind == I::Kind::AbstractFieldRead) {
            if (const auto found = state.abstract_fields.find(key); found != state.abstract_fields.end() &&
                std::all_of(found->second.possible_writers.begin(),found->second.possible_writers.end(),
                    [&](Id other){return state.abstract_distinct.contains(pair(other,address.region));})) {
                auto value = found->second.value;
                value.abstract_origin = found->second.origin;
                put(std::move(value));
            } else {
                // Unknown is not a default value. The model must establish
                // the fact before a caller can rely on a particular state.
                put(state.remember(out));
            }
            return;
        }
        if (!frame.abstract_observation)
            fail(ins.span,"abstract field effects require observation of the native call");
        auto value = arg(1);
        if (value.type != field.type)
            fail(ins.span,"abstract field effect has an incompatible value type");
        // Native addresses from independent observations may alias. Preserve
        // another identity's fact only when its inequality was established.
        for (auto& [other,fact] : state.abstract_fields) {
            if (other.second != ins.field_index || other.first == address.region ||
                state.abstract_distinct.contains(pair(other.first,address.region))) continue;
            if (std::find(fact.possible_writers.begin(),fact.possible_writers.end(),address.region)==fact.possible_writers.end())
                fact.possible_writers.push_back(address.region);
        }
        const auto origin = frame.abstract_call_site.file ? frame.abstract_call_site : ins.span;
        state.abstract_fields.insert_or_assign(key, State::AbstractFieldFact{std::move(value),origin,{}});
        state.effects.push_back("establish abstract field " + std::string(identifiers.find(field.name)));
        return;
    }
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
            if (cls && (cls->lambda_closure || cls->initializer_list_element.class_type) && record(ins.type)) {
                // Zero-initialized generated records contain no live views
                // or ownership. A closure subsequently writes its captures.
                out.record_elements=std::make_shared<std::map<usize,Value>>();
                for (usize index=0;index<cls->fields.size();++index) {
                    Value capture; capture.type=cls->fields[index].type;
                    if (capture.type.pointer_depth) capture.address.kind=AddressKind::Null;
                    else capture.range=Interval::constant(0);
                    out.record_elements->emplace(index,state.remember(std::move(capture)));
                }
            } else if (!scalar(ins.type) && (!cls || !cls->array_element.class_type || !scalar(cls->array_element)))
                fail(ins.span,"zero initialization of this aggregate has no state model");
            if (cls && cls->array_element.class_type && !cls->array_element.pointer_depth &&
                !cls->array_element.reference_access &&
                integer_width(builtin(cls->array_element),program.target_layout.pointer_size) &&
                cls->array_count<=static_cast<usize>(std::numeric_limits<i64>::max())) {
                out.array_initialized=true;
                if (cls->array_count) {
                    const auto n=static_cast<i64>(cls->array_count);
                    Value::IntegralArrayRun run{n-1,1,n,0,0};
                    if (valid_integral_array_run(ins.type,run)) out.integral_array_run=run;
                }
            }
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
        auto value=load(state,pointer,ins.type,ins.span);
        value.diagnostic_pointer_slot={};
        if (ins.type.pointer_depth && pointer.address.kind==AddressKind::Region &&
            !pointer.address.sum_member && !pointer.address.offset_symbol && pointer.address.offset.exact() &&
            pointer.address.offset.low==0) {
            const auto& slot=state.regions.at(pointer.address.region);
            if (slot.kind==RegionKind::Stack && slot.owner_frame==frame.id && slot.storage_frame==frame.id &&
                !slot.parent && !slot.backing && same_object_type(slot.object_type,ins.type))
                value.diagnostic_pointer_slot=pointer.address.region;
        }
        if (fn.abstract_contract && frame.abstract_native_field_addresses.contains(pointer.symbol)) {
            if (frame.abstract_observation) fail(ins.span,"native record field inspection must precede observation");
            frame.abstract_native_field_values.insert(value.symbol);
        }
        put(std::move(value)); return;
    }
    case I::Kind::Store: {
        const auto target=arg(0),replacement=arg(1);
        // Only a direct exact local pointer slot at an independent root is
        // eligible. Caller SSA aliases are not visible in this frame, and
        // uncertainty must never create a new rejection.
        const auto base=[](const Value& value) {
            const auto& a=value.address;
            return a.kind==AddressKind::Region && !a.sum_member && !a.offset_symbol && a.offset.exact() && a.offset.low==0;
        };
        Id old{}, assigned_alias{};
        if (!fn.abstract_contract && call_stack.size()==1 && ins.type.pointer_depth && base(target) &&
            (replacement.address.kind==AddressKind::Null || base(replacement)) &&
            !state.has_children() && state.pending_relinquish.empty() && state.abstract_fields.empty()) {
            const auto& slot=state.regions.at(target.address.region);
            if (slot.kind==RegionKind::Stack && slot.owner_frame==frame.id && slot.storage_frame==frame.id &&
                slot.alive==Liveness::Live && !slot.parent && !slot.backing && !slot.native_exposed &&
                slot.cells.size()==1 && slot.cells.contains(0) && slot.symbolic_cells.empty() &&
                same_object_type(slot.cells.at(0).type,ins.type) &&
                (base(slot.cells.at(0).value) || slot.cells.at(0).value.address.kind==AddressKind::Null)) {
                const auto prior=slot.cells.at(0).value;
                if (base(replacement) && (!base(prior) || prior.address.region!=replacement.address.region)) {
                    const auto& resource=state.regions.at(replacement.address.region);
                    if (resource.kind==RegionKind::Resource && resource.owner_frame==frame.id && !resource.parameter &&
                        resource.alive==Liveness::Live && resource.nullness==Nullness::NonNull && !resource.native_exposed &&
                        !resource.parent && !resource.backing && !resource.native_opaque && !resource.native_module_lease) {
                        usize scanned=0;
                        for (const auto& [id,other]:state.regions) {
                            if (++scanned>512) break;
                            if (id!=target.address.region && other.kind==RegionKind::Stack &&
                                other.owner_frame==frame.id && other.storage_frame==frame.id &&
                                other.alive==Liveness::Live && other.cells.size()==1 && other.cells.contains(0) &&
                                base(other.cells.at(0).value) &&
                                other.cells.at(0).value.address.region==replacement.address.region) {
                                assigned_alias=replacement.address.region;break;
                            }
                        }
                    }
                }
                if (base(prior)) {
                const auto id=prior.address.region;
                const auto& resource=state.regions.at(id);
                if (resource.kind==RegionKind::Resource && resource.owner_frame==frame.id && !resource.parameter &&
                    resource.alive==Liveness::Live && resource.nullness==Nullness::NonNull &&
                    !resource.native_exposed && !resource.parent && !resource.backing && !resource.native_opaque &&
                    !resource.has_objects() && !resource.declared_bytes && !resource.native_module_lease &&
                    (replacement.address.kind==AddressKind::Null || replacement.address.region!=id))
                    old=id;
                }
            }
        }
        // No diagnostic can be recorded for an invalid store.
        store(state,target,replacement,ins.type,ins.span);
        if (assigned_alias && ins.span.file) {
            auto& resource=state.regions.at(assigned_alias);
            resource.alias_assignment_origin=ins.span;
            resource.alias_assignment_slot=target.address.region;
        }
        // A later recovered exact address invalidates any earlier witness.
        if (base(replacement)) {
            auto& resource=state.regions.at(replacement.address.region);
            if (resource.owner_overwrite_origin.file) {
                resource.owner_overwrite_origin={};
                resource.owner_overwrite_replacement={};
            }
        }
        if (!old || !ins.span.file) return;
        usize scan_budget=4096;
        const auto aliases=[&](auto&& self,const Value& value)->bool {
            if (!scan_budget) return true;
            --scan_budget;
            if (value.address.kind==AddressKind::Region) {
                auto id=value.address.region;
                for (usize nesting=0;id && nesting<32;++nesting) {
                    if (id==old) return true;
                    const auto found=state.regions.find(id);
                    if (found==state.regions.end()) return true;
                    id=found->second.parent?found->second.parent:found->second.backing;
                }
                if (id) return true;
            }
            if (value.payload && self(self,*value.payload)) return true;
            if (value.record_elements) for (const auto& [slot,field]:*value.record_elements)
                if (self(self,field)) return true;
            if (value.array_elements) for (const auto& [index,item]:*value.array_elements)
                if (self(self,item)) return true;
            return false;
        };
        // Any visible live alias defeats the witness, including interior
        // addresses and aliases stored in an aggregate or native record.
        for (const auto& [id,region]:state.regions) if (region.alive!=Liveness::Dead) {
            if (!scan_budget || region.native_opaque || region.class_tail) return;
            --scan_budget;
            for (const auto& [offset,cell]:region.cells) if (aliases(aliases,cell.value)) return;
            for (const auto& [offset,cell]:region.symbolic_cells) if (aliases(aliases,cell.value)) return;
        }
        std::set<usize> alias_values;
        for (const auto& [id,value]:frame.values) {
            if (!scan_budget) return;
            if (aliases(aliases,value)) alias_values.insert(id);
        }
        if (!scan_budget) return;
        // A frame retains all previous SSA results, including the stale
        // malloc result which initialized the overwritten slot. Ignore only
        // results with no syntactically reachable future use. Backedges are
        // conservative: a repeated definition/use may suppress this witness.
        using Block=Function::BasicBlock::ID;
        std::vector<std::pair<Block,usize>> pending;
        for (const auto& block:fn.blocks) for (usize index=0;index<block.instructions.size();++index) {
            if (!scan_budget) return;
            --scan_budget;
            if (&block.instructions[index]==&ins) pending.emplace_back(block.id,index+1);
        }
        if (pending.size()!=1) return;
        std::set<std::pair<usize,usize>> visited;
        const auto uses=[&](intermediate::Value::ID id){return id && alias_values.contains(id.index());};
        while (!pending.empty()) {
            if (!scan_budget) return;
            --scan_budget;
            const auto [block_id,first]=pending.back();pending.pop_back();
            if (!block_id || !visited.emplace(block_id.index(),first).second) continue;
            const auto& block=fn.blocks.at(block_id.index());
            for (usize index=first;index<block.instructions.size();++index) {
                if (!scan_budget) return;
                --scan_budget;
                for (auto argument:block.instructions[index].arguments) if (uses(argument)) return;
            }
            const auto& term=block.terminator;
            if (uses(term.value) || uses(term.condition)) return;
            // Lifetime events in the same block may have executed before
            // this store; treating them as live uses is conservative.
            for (const auto& event:fn.lifetime_transitions) {
                if (!scan_budget) return;
                --scan_budget;
                if (event.block==block_id && (uses(event.address) || uses(event.count))) return;
            }
            for (const auto& event:fn.lifetime_ends) {
                if (!scan_budget) return;
                --scan_budget;
                if (event.block==block_id && (uses(event.address) || uses(event.relocation_destination))) return;
            }
            if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) pending.emplace_back(term.target,0);
            if (term.kind==Term::Kind::ConditionalBranch) pending.emplace_back(term.alternate_target,0);
        }
        auto& resource=state.regions.at(old);
        resource.owner_overwrite_origin=ins.span;
        resource.owner_overwrite_replacement=base(replacement)?replacement.address.region:Id{};
        return;
    }
    case I::Kind::Binary: put(binary(state,ins,arg(0),arg(1))); return;
    case I::Kind::Conversion: put(convert(state,ins,arg(0))); return;
    case I::Kind::PointerOffset: put(offset(state,ins,arg(0),arg(1))); return;
    case I::Kind::FieldAddress: {
        if (fn.abstract_contract) {
            const auto base=arg(0);
            const bool original=std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),
                [&](const auto& value){return value.symbol==base.symbol && value.type==base.type;});
            if (frame.abstract_observation || !record(ins.operand_type) || !native_size(ins.operand_type) ||
                (!original && !frame.abstract_native_field_addresses.contains(base.symbol)))
                fail(ins.span,"native record field inspection requires a checked original record argument before observation");
        }
        const auto* cls=program.find(ins.operand_type.class_type);
        if (cls && cls->result_type) {
            auto pointer=resolve_designation(state,arg(0),ins.operand_type);
            access(state,pointer,ins.operand_type,ins.boolean,ins.span);
            if (pointer.address.sum_member)
                fail(ins.span,"nested tagged-union address requires its actual subobject identity");
            auto& storage=state.regions.at(pointer.address.region);
            if (!ins.field_index && ins.boolean) {
                // Only generated copy/move construction may form the tag
                // designation before initialization. Reading it still fails.
                if (cls->failure_transport || !storage.cells.empty() || !storage.fields.empty())
                    fail(ins.span,"tagged-union construction needs vacant destination storage");
            } else {
                if (!storage.cells.contains(0)) fail(ins.span,"tagged-union field requires initialized parent storage");
                const auto& sum=storage.cells.at(0).value;
                if (!sum.alternative || (ins.field_index && ins.field_index!=*sum.alternative+1))
                    fail(ins.span,"tagged-union field is not its active alternative");
                if (ins.boolean) {
                    const auto type=program.result_storage_type(ins.operand_type,*sum.alternative);
                    if (!ins.field_index || cls->failure_transport || sum.payload || storage.fields.contains(ins.field_index) ||
                        builtin(type)==K::kw_void || (!scalar(type) && !record(type) && !structured_array(type)))
                        fail(ins.span,"active payload construction requires its vacant typed slot");
                    const auto width=size(type);
                    if (!width && !structured_array(type)) fail(ins.span,"active payload construction requires a checked layout");
                    auto expected=type;++expected.pointer_depth;
                    if (!same_object_type(ins.type,expected)) fail(ins.span,"active payload construction has the wrong type");
                    const auto id=state.fresh();
                    Region child;child.kind=storage.kind;child.alive=Liveness::Live;child.nullness=Nullness::NonNull;
                    child.parent=pointer.address.region;child.owner_frame=storage.owner_frame;child.object_type=type;
                    child.extent=Interval::constant(width.value_or(0));child.alignment=native_alignment(type);
                    state.regions.emplace(id,std::move(child));
                    storage.fields.emplace(ins.field_index,id);
                    pointer.type=ins.type;pointer.address={AddressKind::Region,id,{0,0}};
                    put(state.remember(pointer));return;
                }
            }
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
            if (fn.abstract_contract) frame.abstract_native_field_addresses.insert(pointer.symbol);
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
        if (ins.type.pointer_depth!=1) fail(ins.span,"string literal encoding lacks a checked native representation");
        auto element=ins.type;element.remove_pointers();
        region.object_type=element;
        const auto add_unit=[&](i64 offset,i64 value) {
            Value unit;unit.type=element;unit.range=Interval::constant(value);
            region.cells.emplace(offset,Cell{element,state.remember(unit)});
        };
        if (builtin(element)==K::kw_wchar && !ins.pointer_constant) {
            const auto utf16=frontend::decode_wide_string_units(ins.string_literal);
            if (!utf16) fail(ins.span,"invalid wide literal code-unit encoding");
            region.extent=Interval::constant(static_cast<i64>(utf16->size()+1)*2);
            if (utf16->size()<=4096) {
                for (usize index=0;index<utf16->size();++index) add_unit(static_cast<i64>(index)*2,(*utf16)[index]);
            }
            // Exactly the same native trailing zero as the backend.
            add_unit(static_cast<i64>(utf16->size())*2,0);
        } else if (builtin(element)==K::kw_char) {
            std::optional<std::string> bytes;
            if (ins.pointer_constant) bytes=ins.pointer_constant->code_units;
            else if (frontend::string_literal_encoding(ins.string_literal)==frontend::StringLiteralEncoding::wide)
                bytes=frontend::decode_wide_string_bytes(ins.string_literal);
            else bytes=frontend::decode_narrow_string(ins.string_literal);
            if (!bytes) fail(ins.span,"string literal encoding lacks a checked native representation");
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
            // A successful fallible function can return an ordinary tagged
            // union. Its success transport encloses that union as a value,
            // not as a second payload storage allocation. Validate the
            // active nested alternative recursively; never manufacture a
            // payload or relax owned raised-payload checks above.
            const auto constructed=[&](auto&& self,const Value& value,Type expected)->bool {
                budget(ins.span);
                if (!same_object_type(value.type,expected)) return false;
                if (scalar(expected)) return true;
                const auto* nested=program.find(expected.class_type);
                if (nested && nested->result_type && !nested->failure_transport && !expected.pointer_depth && !expected.reference_access) {
                    if (!value.alternative || *value.alternative>=nested->result_alternatives.size()) return false;
                    const auto alternative=nested->result_alternatives[*value.alternative];
                    if (builtin(alternative)==K::kw_void && !alternative.pointer_depth) return !value.payload;
                    return value.payload && self(self,*value.payload,alternative);
                }
                return record(expected) && value.record_elements && nested && value.record_elements->size()==nested->fields.size();
            };
            if (ins.arguments.size()!=1 || !constructed(constructed,arg(0),type))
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
        if (state.child_first_id) {
            // Explicitly bound source-defined global identities can be
            // reached by the actual callback, without giving it any
            // permission for unrelated named globals. Include the whole
            // deliberately associated group before the first actual access.
            bool associated=false;
            if (!ins.boolean && executable_target && state.running_program && !state.independent_library_globals &&
                !program.thread_local_slots.contains(slot)) {
                const auto found=state.global_slots.find(slot);
                if (found!=state.global_slots.end()) {
                    const auto id=found->second;
                    if (state.mutexes.contains(id) || state.protected_by.contains(id)) {
                        const auto guard=state.protected_by.contains(id)?state.protected_by.at(id):id;
                        const auto& group=state.mutexes.at(guard).protected_regions;
                        if (state.regions.at(guard).kind!=RegionKind::Global || state.regions.at(guard).alive!=Liveness::Live ||
                            state.regions.at(guard).native_exposed ||
                            std::any_of(group.begin(),group.end(),[&](Id object) {
                                const auto& region=state.regions.at(object);
                                return region.kind!=RegionKind::Global || region.alive!=Liveness::Live || region.native_exposed;
                            }))
                            fail(ins.span,"shared global mutex group lacks established live global identities");
                        state.child_shared_mutex_regions.insert(guard);
                        state.child_shared_mutex_regions.insert(group.begin(),group.end());
                        associated=true;
                    }
                }
            }
            if (!associated) {
                // A child has a separate instance of each thread-local
                // scalar, initialized by the native accessor/guard graph.
                // Never use the parent's TLS or arbitrary shared globals.
                if (slot>=program.globals.size() || !program.thread_local_slots.contains(slot))
                    fail(ins.span,"child global access is outside the initial thread proof slice");
                const auto type=program.globals[slot];
                if (!scalar(type) || type.pointer_depth || type.reference_access || !integer_width(builtin(type),program.target_layout.pointer_size))
                    fail(ins.span,"child thread-local access requires a scalar integral object without cleanup obligations");
            }
        }
        if (!state.running_program || slot>=program.globals.size())
            fail(ins.span,"global access requires a checked program initialization context");
        if (slot<program.named_storage.size()) {
            const auto& named=program.named_storage[slot];
            const bool source_owned=program.materialized_source_global_slots.contains(slot) &&
                !named.external && !named.dynamic_import && named.native_symbol.empty() && !named.import_library.empty();
            if ((named.external || !named.import_library.empty() || !named.native_symbol.empty()) && !source_owned)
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
            const auto* cls=program.find(type.class_type);
            const bool sum=cls && !type.pointer_depth && cls->result_type && !cls->failure_transport;
            if (!same_object_type(type,ins.operand_type) || (!scalar(type) && !record(type) && !sum && !size(type) && !structured_array(type)))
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
        // A projected ordinary immutable record has a verified private
        // constructor slice which cannot expose its address. Once a later
        // designation becomes observable, freeze its actual completed
        // lifetime and every already materialized scalar field. A cast
        // must not turn its declaration's readonly storage writable.
        if (!ins.boolean && program.materialized_source_global_slots.contains(slot) &&
            program.source_global_initializers.contains(slot)) {
            const auto freeze=[&](auto&& self,Id id)->void {
                auto& region=state.regions.at(id);
                region.read_only=true;
                for (const auto& [field,child]:region.fields) self(self,child);
            };
            freeze(freeze,it->second);
        }
        out.address={AddressKind::Region,it->second,{0,0}};
        put(state.remember(std::move(out)));return;
    }
    case I::Kind::IndirectCall: case I::Kind::Call:
        fail(ins.span,"call must be evaluated by the state-transition engine");
    case I::Kind::RegisterDestruction: {
        if (state.child_first_id || state.has_children()) fail(ins.span,"concurrent cleanup registration is outside the thread proof slice");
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
        if (region.declared_bytes || region.has_objects())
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
