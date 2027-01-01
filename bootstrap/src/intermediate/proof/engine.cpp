#include "intermediate/proof/engine.hpp"
#include "intermediate/native_symbol.hpp"
#include "intermediate/proof/numeric.hpp"
#include "intermediate/proof/suspended_state.hpp"
#include "core/intrinsic.hpp"
#include "core/integer_literal.hpp"
#include "core/native_stack.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <variant>
#include <magic_enum/magic_enum.hpp>

namespace intermediate::proof {

void OutcomeState::restore() const {
    if (!packet) return;
    SuspendedStateStorage::restore(storage,*packet);packet.reset();
}
State& OutcomeState::get() { restore();return storage; }
const State& OutcomeState::get() const { restore();return storage; }

// Opt-in diagnostics only. Timings and native stack samples are never proof
// facts, never change the exploration budget, and never enter proof reports.
struct ExecutionProfile {
    using Clock=std::chrono::steady_clock;
    static constexpr std::uintptr_t no_sample=~std::uintptr_t{};
    bool enabled{}, stack_trace{}, call_trace{};
    unsigned long long session{};
    std::uintptr_t stack_low{},stack_high{};
    std::uintptr_t anchor{}, maximum_growth{}, minimum_remaining{no_sample};
    std::uintptr_t next_growth{};
    usize root{},budget_calls{},maximum_depth{},next_depth{};
    std::string_view name;
    Clock::time_point started;
    bool active{};
    struct CallStats {
        std::string_view name;
        usize invocations{}, external_invocations{}, dispatches{}, scalar_summary_returns{}, linear_summary_calls{},byte_plan_calls{};
        usize inclusive_budgets{}, self_budgets{};
        Clock::duration inclusive{},self{};
        bool reported{};
    };
    struct Invocation;
    std::vector<CallStats> call_stats;
    Invocation* current_invocation{};

    explicit ExecutionProfile(core::NativeStackRange bounds,usize functions) noexcept {
        const auto* setting=std::getenv("CRUCIBLE_PROOF_PROFILE");
        if (!setting) return;
        const std::string_view value(setting);
        stack_trace=value=="stack";
        call_trace=value=="calls";
        enabled=stack_trace || call_trace || value=="1";
        if (!enabled) return;
        // A failed diagnostic allocation cannot change verification. Keep
        // ordinary per-root profiling, and omit only detailed call metrics.
        if (call_trace) try { call_stats.resize(functions); }
        catch (...) { call_trace=false; }
        static std::atomic<unsigned long long> sequence{};
        session=sequence.fetch_add(1,std::memory_order_relaxed)+1;
        // This is only a sampled OS allocation range; it is not a
        // guarantee about the bytes needed by any future C++ frame.
        stack_low=bounds.low;stack_high=bounds.high;
    }

    void begin(usize id,std::string_view label) noexcept {
        if (!enabled) return;
        root=id;name=label;active=true;budget_calls=0;maximum_depth=0;
        if (call_trace) {
            std::fill(call_stats.begin(),call_stats.end(),CallStats{});
            current_invocation=nullptr;
        }
        maximum_growth=0;minimum_remaining=no_sample;
        anchor=reinterpret_cast<std::uintptr_t>(&id);
        next_growth=64*1024;next_depth=4;
        started=Clock::now();
        std::fprintf(stderr,"PROOF_PROFILE begin session=%llu root=%zu name=%.*s stack_range=%llu\n",
            session,root,static_cast<int>(name.size()),name.empty()?"":name.data(),
            static_cast<unsigned long long>(stack_high>stack_low?stack_high-stack_low:0));
        std::fflush(stderr);
    }

    void sample(std::uintptr_t address,usize depth,usize steps,usize paths,usize callee) noexcept {
        if (!active) return;
        ++budget_calls;
        maximum_depth=std::max(maximum_depth,depth);
        const auto growth=address<anchor?anchor-address:address-anchor;
        maximum_growth=std::max(maximum_growth,growth);
        if (stack_low && address>=stack_low && address<stack_high)
            minimum_remaining=std::min(minimum_remaining,address-stack_low);
        if (!stack_trace || (growth<next_growth && depth<next_depth)) return;
        // Don't attempt extra diagnostic I/O near the sampled lower bound.
        // Earlier flushed milestones remain useful if a later call overflows.
        if (minimum_remaining!=no_sample && minimum_remaining<96*1024) return;
        const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started).count();
        std::fprintf(stderr,"PROOF_PROFILE stack session=%llu root=%zu callee=%zu elapsed_ms=%lld steps=%zu paths=%zu depth=%zu growth=%llu min_remaining=%llu\n",
            session,root,callee,static_cast<long long>(elapsed),steps,paths,depth,
            static_cast<unsigned long long>(maximum_growth),
            static_cast<unsigned long long>(minimum_remaining==no_sample?0:minimum_remaining));
        std::fflush(stderr);
        next_growth=std::max(next_growth,(growth/(64*1024)+1)*(64*1024));
        next_depth=std::max(next_depth,(depth/4+1)*4);
    }

    // Each admitted invocation is a real interpreter/foreign transition,
    // including speculative scalar evaluations. Ordinary call dispatch and
    // summary reuse counters are tracked separately. Inclusive metrics include
    // nested admitted invocations; self excludes those invocations, not all
    // internal compiler helper work. These are diagnostic identities only.
    CallStats* callee(Function::ID id,std::string_view label) noexcept {
        if (!call_trace || !active || !id || id.index()>=call_stats.size()) return nullptr;
        auto& stats=call_stats[id.index()];
        stats.name=label;
        return &stats;
    }
    struct Invocation {
        ExecutionProfile* owner{};
        Invocation* parent{};
        CallStats* stats{};
        Clock::time_point started;
        Clock::duration child_time{};
        usize initial_budgets{},child_budgets{};
        Invocation(ExecutionProfile* profile,Function::ID id,std::string_view label,bool external) noexcept {
            if (!profile || !(stats=profile->callee(id,label))) return;
            owner=profile;parent=owner->current_invocation;owner->current_invocation=this;
            if (external) ++stats->external_invocations;
            else ++stats->invocations;
            initial_budgets=owner->budget_calls;
            started=Clock::now();
        }
        ~Invocation() {
            if (!owner) return;
            const auto elapsed=Clock::now()-started;
            const auto budgets=owner->budget_calls-initial_budgets;
            stats->inclusive+=elapsed;
            stats->self+=elapsed>child_time?elapsed-child_time:Clock::duration{};
            stats->inclusive_budgets+=budgets;
            stats->self_budgets+=budgets>child_budgets?budgets-child_budgets:0;
            owner->current_invocation=parent;
            if (parent) { parent->child_time+=elapsed;parent->child_budgets+=budgets; }
        }
        Invocation(const Invocation&)=delete;
        Invocation& operator=(const Invocation&)=delete;
    };

    void print_calls() noexcept {
        if (!call_trace) return;
        constexpr usize limit=16;
        constexpr usize missing=std::numeric_limits<usize>::max();
        const auto top=[&](auto score) {
            std::array<usize,limit> ranking;ranking.fill(missing);
            for (usize index=0;index<call_stats.size();++index) {
                if (!score(call_stats[index])) continue;
                for (usize place=0;place<limit;++place) {
                    if (ranking[place]==missing || score(call_stats[index])>score(call_stats[ranking[place]])) {
                        for (usize move=limit-1;move>place;--move) ranking[move]=ranking[move-1];
                        ranking[place]=index;break;
                    }
                }
            }
            for (const auto index:ranking) {
                if (index==missing) break;
                auto& stats=call_stats[index];
                if (stats.reported) continue;
                stats.reported=true;
                const auto inclusive=std::chrono::duration_cast<std::chrono::microseconds>(stats.inclusive).count();
                const auto self=std::chrono::duration_cast<std::chrono::microseconds>(stats.self).count();
                std::fprintf(stderr,"PROOF_PROFILE callee session=%llu root=%zu callee=%zu name=%.*s invoke=%zu external=%zu dispatch=%zu scalar_summary_returns=%zu linear_summary_calls=%zu byte_plan_calls=%zu inclusive_us=%lld self_us=%lld inclusive_budgets=%zu self_budgets=%zu\n",
                    session,root,index+1,static_cast<int>(stats.name.size()),stats.name.empty()?"":stats.name.data(),
                    stats.invocations,stats.external_invocations,stats.dispatches,stats.scalar_summary_returns,stats.linear_summary_calls,stats.byte_plan_calls,
                    static_cast<long long>(inclusive),static_cast<long long>(self),stats.inclusive_budgets,stats.self_budgets);
            }
        };
        // Bounded union of top inclusive, self, and actual invocation counts.
        top([](const CallStats& stats){return stats.inclusive.count();});
        top([](const CallStats& stats){return stats.self.count();});
        top([](const CallStats& stats){return stats.invocations+stats.external_invocations;});
        top([](const CallStats& stats){return stats.dispatches;});
    }

    void finish(usize steps,usize paths,const char* status) noexcept {
        if (!active) return;
        const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-started).count();
        std::fprintf(stderr,"PROOF_PROFILE end session=%llu root=%zu status=%s elapsed_us=%lld steps=%zu paths=%zu budget_calls=%zu max_depth=%zu max_growth=%llu min_remaining=%llu\n",
            session,root,status,static_cast<long long>(elapsed),steps,paths,budget_calls,maximum_depth,
            static_cast<unsigned long long>(maximum_growth),
            static_cast<unsigned long long>(minimum_remaining==no_sample?0:minimum_remaining));
        print_calls();
        std::fflush(stderr);
        active=false;
    }

    struct Root {
        ExecutionProfile* owner;
        const usize& steps;
        const usize& paths;
        const char* status{"interrupted"};
        Root(ExecutionProfile* profile,usize id,std::string_view name,const usize& performed,const usize& alternatives) noexcept
            : owner(profile),steps(performed),paths(alternatives) {
            if (owner) owner->begin(id,name);
        }
        ~Root() { if (owner) owner->finish(steps,paths,status); }
    };
};

[[noreturn]] void Engine::fail(SourceSpan span, std::string message) const {
    core::Error error{core::ErrorCode::StateProofFailed, span, std::move(message)};
    for (auto it = call_stack.rbegin(); it != call_stack.rend(); ++it)
        if (const auto* fn = program.find(*it))
            error.add_note("while establishing state contract of " + std::string(identifiers.find(fn->name)));
    throw Failure(std::move(error));
}

std::optional<Failure::InputWitness> Engine::input_witness(const State& state,const Value& value) {
    const auto& address=value.address;
    const auto origin=value.diagnostic_pointer_origin?value.diagnostic_pointer_origin:value.symbol;
    if (!origin || value.diagnostic_pointer_origin_blocked || !value.type.pointer_depth || address.sum_member ||
        address.scalar_lifetime || address.prefix_origin || !address.offset.exact() ||
        address.kind==AddressKind::Sentinel) return {};
    if (address.offset_symbol) {
        // A fixed array designation can carry an explicit affine offset ID
        // even when its mathematical displacement is a constant. That is
        // still the exact incoming address. Admit only its recorded constant
        // expression, not a symbolic offset that happens to have a narrow
        // current interval. Callee-local derivations retain their separate
        // diagnostic origin and therefore still cannot blame the caller.
        const auto bound=state.pointer_offsets.find(address.offset_symbol);
        if (bound==state.pointer_offsets.end() || !bound->second.terms.empty() ||
            bound->second.constant!=address.offset.low) return {};
    }
    Failure::InputWitness result;
    result.symbol=origin;result.region=address.region;result.kind=address.kind;result.offset=address.offset;
    result.designation_type=value.type;
    if (address.kind!=AddressKind::Region) return result;
    const auto at=state.regions.find(address.region);
    if (at==state.regions.end()) return {};
    const auto& region=at->second;
    // Complete simple backing only. A compound/overlay/member state may
    // have been changed by the callee; do not guess an input requirement.
    if (region.parent || region.backing || region.occupant || region.placement_object || region.has_objects() ||
        !region.fields.empty() || !region.ended_objects.empty() || !region.scalar_lifetimes.empty() ||
        !region.symbolic_cells.empty() || !region.initialized_ranges.empty() || region.terminated_string ||
        region.retired_typed_prefix || region.borrowed_value || !region.possible_releases.empty() ||
        region.cells.size()>32) return {};
    result.nullness=region.nullness;result.alive=region.alive;result.region_kind=region.kind;result.object_type=region.object_type;
    result.owner=region.owner_frame;result.storage=region.storage_frame;result.extent=state.extent(region);
    result.extent_symbol=region.extent_symbol;result.alignment=region.alignment;result.alignment_symbol=region.alignment_symbol;
    result.storage_ended=region.storage_ended;result.discarded=region.discarded_range;
    result.foreign_consumed=region.foreign_consumed;result.exposed=region.native_exposed;
    result.initialized_all=region.initialized_all;result.initialization_forgotten=region.initialization_forgotten;
    result.readable=region.readable;result.read_only=region.read_only;result.declared_bytes=region.declared_bytes;
    for (const auto& [offset,cell]:region.cells) result.cells.emplace_back(offset,cell.type);
    return result;
}
std::optional<Failure::IndexWitness> Engine::index_witness(const State& state,const Value& value) const {
    if (!value.symbol || value.type.pointer_depth || value.type.reference_access ||
        !integer_width(builtin(value.type),program.target_layout.pointer_size)) return {};
    const auto interval=state.interval(value);
    if (!interval.exact() || interval.low<0) return {};
    return Failure::IndexWitness{value.symbol,value.type,interval};
}
[[noreturn]] void Engine::fail_input_predicate(const State& state,const Value& input,SourceSpan span,
    std::string message,std::string predicate,std::string help,const Value* index) const {
    try {fail(span,std::move(message));}
    catch (Failure& failure) {
        failure.actual_index_predicate=index!=nullptr;
        const auto bound=index?index_witness(state,*index):std::optional<Failure::IndexWitness>{};
        if ((!index || bound))
            if (auto witness=input_witness(state,input))
                failure.actual_input_predicate=Failure::ActualInputPredicate{std::move(*witness),bound,std::move(predicate),std::move(help)};
        throw;
    }
}

[[noreturn]] void Engine::undestroyed(SourceSpan exit, const State& state, Id id, std::string message) const {
    const auto& region=state.regions.at(id);
    core::Error error{core::ErrorCode::StateProofFailed,exit,std::move(message)};
    if (region.construction_origin.file) error.add_label(region.construction_origin,"byte lifetimes established here");
    else error.add_note("outstanding lifetime: " + describe_region(state,id));
    if (region.abandonment_origin.file) error.add_label(region.abandonment_origin,"owner abandoned without ending these byte lifetimes");
    for (auto it=call_stack.rbegin();it!=call_stack.rend();++it)
        if (const auto* fn=program.find(*it)) error.add_note("while establishing state contract of " + std::string(identifiers.find(fn->name)));
    error.add_help("Destroy live objects; explicitly discard their byte lifetimes before release, or return the owning storage.");
    throw Failure(std::move(error));
}

void Engine::guard_native_stack(SourceSpan span) const {
#ifdef _WIN32
    // Win64 MSVC can probe an entire very large interpreter frame in its
    // prologue, before that frame's first budget call. Keep reserve for the
    // next frame, its helper calls, and a normal diagnostic unwind. This is
    // an operational rejection, not a proof fact or permission to skip work.
    constexpr std::uintptr_t minimum_headroom=512*1024;
    const auto probe=reinterpret_cast<std::uintptr_t>(&span);
    if (!native_stack_low || probe<native_stack_low || probe>=native_stack_high ||
        probe-native_stack_low<minimum_headroom)
        fail(span,"native verifier stack headroom exhausted; no proof was established");
#else
    (void)span;
#endif
}

[[noreturn]] void Engine::overwritten_resource(SourceSpan later,const State& state,Id id,std::string message) const {
    const auto& region=state.regions.at(id);
    if (!region.owner_overwrite_origin.file) fail(later,std::move(message));
    core::Error error{core::ErrorCode::StateProofFailed,region.owner_overwrite_origin,
        "assignment overwrites the last tracked address of an owned resource"};
    if (later.file) error.add_label(later,std::move(message));
    error.add_note("outstanding ownership: " + describe_region(state,id));
    for (auto it=call_stack.rbegin();it!=call_stack.rend();++it)
        if (const auto* fn=program.find(*it)) error.add_note("while establishing state contract of " + std::string(identifiers.find(fn->name)));
    error.add_help("Preserve another address, release the old allocation before replacing it, or transfer ownership.");
    throw Failure(std::move(error));
}

void Engine::budget(SourceSpan span) {
    if (profile) profile->sample(reinterpret_cast<std::uintptr_t>(&span),call_stack.size(),steps,paths,
        call_stack.empty()?0:call_stack.back().index()+1);
    if (stop.stop_requested()) fail(span,"state verification cancelled");
    guard_native_stack(span);
    if (++steps > 200000 || paths > 4096 || call_stack.size() > 64)
        fail(span,"state exploration budget exhausted after "+std::to_string(steps)+" steps, "+
            std::to_string(paths)+" paths and "+std::to_string(call_stack.size())+" call frames; no proof was established");
    // A public source-only declaration does not need expensive speculative
    // independent exploration to be usable. The small optimization budget
    // only decides whether to retain a native binding; actual caller proof
    // is still mandatory and uses its ordinary safety budget.
    if (optional_source_inference && (steps>4096 || paths>128))
        fail(span,"optional native contract inference budget exhausted; exact source replay required");
    if (scalar_partition_probe_depth && (steps>8192 || paths>128))
        fail(span,"speculative scalar summary exceeded its exploration budget");
    if (recursive_budget_start && ((steps>=recursive_budget_start->first && steps-recursive_budget_start->first>16384) ||
        (paths>=recursive_budget_start->second && paths-recursive_budget_start->second>512)))
        fail(span,"recursive state expansion needs a reusable summary; state exploration budget exhausted");
}

Engine::Json Engine::location(SourceSpan span) const {
    Json result{{"offset",span.offset},{"length",span.length}};
    if (span.file) result["file"] = frontend::source_path_to_utf8(sources.get(span.file).canonical_path);
    return result;
}

Engine::Json Engine::value_fact(const State& state, const Value& value) const {
    const auto interval = [](Interval r) {
        return Json{{"minimum",r.low_known ? Json(r.low) : Json(nullptr)},
            {"maximum",r.high_known ? Json(r.high) : Json(nullptr)}};
    };
    Json fact{{"description",describe(state,value)}};
    if (value.address.kind==AddressKind::Region) {
        const auto& region=state.regions.at(value.address.region);
        fact["kind"]="region";
        fact["identity"]=value.address.region;
        fact["lifetime"]=region.alive==Liveness::Live?"live":region.alive==Liveness::Dead?"ended":"unproved";
        fact["offset"]=interval(value.address.offset);
        fact["extent"]=interval(state.extent(region));
        fact["family"]=region.family;
        if (region.native_module_lease) fact["moduleLease"]=true;
        fact["declaredByteLifetimes"]=region.declared_bytes;
        fact["extentSymbol"]=region.extent_symbol;
        if (value.address.offset_symbol) fact["offsetSymbol"]=value.address.offset_symbol;
        fact["ownerFrame"]=region.owner_frame;
        fact["nullness"]=region.nullness==Nullness::Null?"null":region.nullness==Nullness::NonNull?"non_null":"unproved";
        if (region.parameter) fact["parameter"]=*region.parameter+1;
    } else if (value.record_elements) {
        fact["kind"]="record";fact["fields"]=Json::array();
        for (const auto& [index,member]:*value.record_elements) {
            auto field=value_fact(state,member);field["index"]=index;
            fact["fields"].push_back(std::move(field));
        }
    } else if (value.function) { fact["kind"]="function";fact["target"]=value.function.index()+1; }
    else if (value.alternative) {
        fact["kind"]="result"; fact["alternative"]=*value.alternative;
        if (value.payload) fact["payload"]=value_fact(state,*value.payload);
    } else if (value.type.pointer_depth) fact["kind"]=value.address.kind==AddressKind::Null?"null":
        value.address.kind==AddressKind::Sentinel?"failure_sentinel":"unproved_address";
    else { fact["kind"]="numeric";fact["range"]=interval(state.interval(value)); }
    return fact;
}
void Engine::point(const Function& fn, const State& state, const Frame& frame, const I& ins, bool after) {
    if (!record_points || call_stack.size() != 1 || points.size() >= 2048 || !ins.span.file) return;
    Json facts = Json::array();
    const auto append=[&](intermediate::Value::ID id) {
        if (!id) return;
        auto fact=value_fact(state,lookup(frame,id));
        fact["value"]=id.index()+1;
        facts.push_back(std::move(fact));
    };
    for (auto id : ins.arguments) append(id);
    if (after) append(ins.result);
    points.push_back({{"function",identifiers.find(fn.name)},{"location",location(ins.span)},
        {"operation",magic_enum::enum_name(ins.kind)},{"phase",after?"after":"before"},{"facts",std::move(facts)},
        {"assumptions",state.assumptions},{"requirements",state.requirements}});
}

Value Engine::symbolic_input(State& state,Type type,usize index,std::string path,SourceSpan span) {
    budget(span);
    Value value;value.type=type;
    if (type.pointer_depth) {
        const auto id=state.fresh();
        Region region;region.kind=RegionKind::Parameter;region.parameter=index;region.parameter_path=std::move(path);
        // A declared pointer type describes the required object, not proof
        // that any live storage or initialized member actually exists.
        if (type.pointer_depth==1) {
            auto designated=type;designated.remove_pointers();designated.reference_access=0;
            // Retain the original integral pointee type for caller-checked
            // counted native contracts as well. This does not establish
            // storage, alignment, initialization or a single live element.
            // A later pointer cast cannot replace this input designation.
            const auto kind=builtin(designated);
            if (record(designated) || (scalar(designated) && kind!=K::kw_bool &&
                integer_width(kind,program.target_layout.pointer_size)))
                region.object_type=designated;
        }
        region.read_only=type.reference_access==1;
        state.regions.emplace(id,std::move(region));
        value.address={AddressKind::Region,id,{0,0}};
    } else if (record(type)) {
        const auto* cls=program.find(type.class_type);
        value.record_elements=std::make_shared<std::map<usize,Value>>();
        for (usize slot=0;slot<cls->fields.size();++slot) {
            const auto& field=cls->fields[slot];
            value.record_elements->emplace(slot,symbolic_input(state,field.type,index,
                path+"."+std::string(identifiers.find(field.name)),span));
        }
    } else if (const auto* cls=program.find(type.class_type);cls && cls->array_element.class_type && cls->array_count<=4096) {
        // A value argument has already read its elements. This does not
        // establish any lifetime for pointers contained in those elements.
        if (scalar(cls->array_element)) {
            const auto width=size(cls->array_element);
            if (!width) fail(span,"array parameter has no proved element representation");
            value.array_initialized=true;
            value.array_elements=std::make_shared<std::map<i64,Value>>();
            for (usize element=0;element<cls->array_count;++element)
                value.array_elements->emplace(static_cast<i64>(element)* *width,
                    symbolic_input(state,cls->array_element,index,path+"["+std::to_string(element)+"]",span));
        } else if (structured_array(type)) {
            value.record_elements=std::make_shared<std::map<usize,Value>>();
            for (usize element=0;element<cls->array_count;++element)
                value.record_elements->emplace(element,symbolic_input(state,cls->array_element,index,
                    path+"["+std::to_string(element)+"]",span));
        } else fail(span,"array parameter requires a supported element state");
    } else {
        value.range=numeric_type_range(type);
        if (!scalar(type)) fail(span,"aggregate or tagged-union parameter needs a refined input model");
    }
    return state.remember(std::move(value));
}

Value Engine::symbolic_parameter(State& state,const Function::Parameter& parameter,usize index) {
    auto value=symbolic_input(state,parameter.type,index,"",parameter.span);
    if (!parameter.type.pointer_depth && scalar(parameter.type)) state.parameter_symbols.emplace(value.symbol,index);
    const auto record_members=[&](auto&& self,const Value& member)->void {
        if (!member.type.pointer_depth && scalar(member.type) && member.symbol)
            state.parameter_member_symbols.insert(member.symbol);
        if (member.record_elements) for (const auto& [slot,nested]:*member.record_elements) self(self,nested);
    };
    if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) record_members(record_members,member);
    return value;
}

void Engine::leave_frame(State& state, Id frame, Id caller, const Value& result, SourceSpan span, bool terminated) {
    if (!terminated) for (const auto& [id,owner]:state.pending_relinquish)
        if (owner==frame) fail(span,"relinquished object has no completed lifetime transition");
    const Value* transferred = &result;
    while (transferred->payload) transferred = transferred->payload.get();
    // Validate and transfer the returned failure object before inspecting any
    // allocation debt reachable from it. Its backing allocations may have
    // been created *before* failure transport storage, so numeric region-ID
    // iteration cannot define ownership transfer order.
    std::set<Id> returned_failure_regions;
    if (!terminated) for (auto& [id,region]:state.regions) {
        if (region.owner_frame!=frame || region.kind!=RegionKind::Stack || !region.failure_storage || region.failure_released) continue;
        const auto* cls=program.find(result.type.class_type);
        const bool transport=region.alive==Liveness::Live && cls && cls->failure_transport && result.alternative && *result.alternative!=0 &&
            result.payload && result.payload->address.kind==AddressKind::Region && result.payload->address.region==id &&
            result.payload->address.offset.exact() && result.payload->address.offset.low==0 && !result.payload->address.offset_symbol;
        if (!transport) fail(span,"scope exit leaves owned failure payload unreleased");
        const auto reown=[&](auto&& self,Id moved)->void {
            if (!returned_failure_regions.insert(moved).second) return;
            auto& item=state.regions.at(moved);item.owner_frame=caller;
            // These are actual materialized subobjects of the validated
            // returned failure. Raw pointer fields are not followed here.
            for (const auto& [slot,child]:item.fields) self(self,child);
        };
        reown(reown,id);
        state.effects.push_back("transfer failure payload ownership");
    }
    // A caller-owned object may reach an allocation through another allocation
    // created in this very call (e.g. an arena's pointer-vector backing).
    // Establish the exact rooted graph before retiring any stack or checking
    // debts: the inner allocation can have a smaller region ID than its owner.
    // This transports destruction responsibility, never a new lifetime or an
    // exclusive native capability. The original direct transfer rules below
    // are unchanged; this extra slice recognizes only concrete pointer slots.
    std::set<Id> rooted_resource_transfers;
    if (!terminated && caller && !state.has_children() && !state.child_first_id &&
        std::any_of(state.regions.begin(),state.regions.end(),[&](const auto& entry) {
            const auto& region=entry.second;
            return region.kind==RegionKind::Resource && region.owner_frame==frame && region.alive==Liveness::Live;
        })) {
        const auto live_storage=[](const Region& region) {
            return region.alive==Liveness::Live && region.nullness==Nullness::NonNull &&
                !region.storage_ended && !region.discarded_range && !region.foreign_consumed &&
                !region.retired_typed_prefix && !region.initialization_forgotten &&
                !region.native_exposed && !region.native_global_publication_blocked &&
                !region.native_opaque && region.readable && region.possible_releases.empty();
        };
        // A genuine still-live stack object, not one of the exiting call's
        // temporaries or a class overlay in unproved backing storage.
        const auto surviving_stack=[&](Id id) {
            std::set<Id> visited;
            while (visited.insert(id).second) {
                const auto found=state.regions.find(id);
                if (found==state.regions.end()) return false;
                const auto& region=found->second;
                if (region.kind!=RegionKind::Stack || !live_storage(region) ||
                    !region.owner_frame || region.owner_frame==frame || region.backing ||
                    region.placement_object || region.occupant) return false;
                if (!region.parent)
                    return region.storage_frame && region.storage_frame!=frame;
                const auto parent=state.regions.find(region.parent);
                if (parent==state.regions.end() ||
                    std::none_of(parent->second.fields.begin(),parent->second.fields.end(),
                        [&](const auto& member) { return member.second==id; })) return false;
                id=region.parent;
            }
            return false;
        };
        std::set<Id> reachable;
        std::vector<Id> pending;
        const auto base_edge=[&](const Value& value) {
            const auto& address=value.address;
            if (!value.type.pointer_depth || value.type.reference_access ||
                address.kind!=AddressKind::Region || address.offset_symbol ||
                !address.offset.exact() || address.offset.low!=0 || address.sum_member ||
                address.scalar_lifetime || address.prefix_origin) return;
            const auto found=state.regions.find(address.region);
            if (found==state.regions.end()) return;
            const auto& target=found->second;
            // An exact raw base of a real live memory allocation, not an
            // object/element designation, inferred handle or retired storage.
            // Retention/exposure flags on this liability are left intact; a
            // transfer of the debt does not authorize access or release.
            if (target.kind!=RegionKind::Resource || target.alive!=Liveness::Live ||
                target.nullness!=Nullness::NonNull || target.all_ones_address.value_or(false) ||
                target.parent || target.backing || target.placement_object || target.occupant ||
                target.storage_ended || target.discarded_range || target.foreign_consumed ||
                target.retired_typed_prefix || target.native_opaque || !target.owner_frame ||
                !target.possible_releases.empty() || !target.family.starts_with("abstract memory ")) return;
            if (!reachable.insert(address.region).second) return;
            if (target.owner_frame==frame) rooted_resource_transfers.insert(address.region);
            // Only a cell in a proved, unexposed container can carry another
            // exact edge. An exposed target can retain its original debt and
            // flags, but its contents grant no graph-reachability evidence.
            if (live_storage(target)) pending.push_back(address.region);
        };
        const auto exact_pointer_cell=[&](const Cell& cell) {
            return cell.type.pointer_depth && !cell.type.reference_access &&
                cell.value.type.pointer_depth && !cell.value.type.reference_access &&
                same_object_type(cell.type,cell.value.type);
        };
        // Seed the graph with surviving physical stack slots. A materialized
        // pointer member has one exact initialized cell at offset zero.
        for (const auto& [id,region]:state.regions) {
            if (region.kind!=RegionKind::Stack || !region.cells.contains(0) ||
                !exact_pointer_cell(region.cells.at(0)) ||
                !same_object_type(region.object_type,region.cells.at(0).type) ||
                !surviving_stack(id)) continue;
            const auto width=size(region.cells.at(0).type);
            const Address slot{AddressKind::Region,id,{0,0}};
            if (width && *width>0 && covered(state,region,slot,*width))
                base_edge(region.cells.at(0).value);
        }
        // The returned value already carries any exact base identity it
        // transports. Follow only its actual immutable value constituents.
        const auto returned_bases=[&](auto&& self,const Value& value)->void {
            base_edge(value);
            if (value.payload) self(self,*value.payload);
            if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) self(self,member);
            if (value.array_elements) for (const auto& [slot,member]:*value.array_elements) self(self,member);
        };
        returned_bases(returned_bases,*transferred);
        // Reach a fixed point over exact initialized pointer cells in actual
        // live backing objects. Unknown aliases, symbolic slots and stale
        // cells never become edges. Unrooted cycles have no starting witness.
        for (usize index=0;index<pending.size();++index) {
            const auto id=pending[index];
            const auto& region=state.regions.at(id);
            if (!live_storage(region)) continue;
            for (const auto& [offset,cell]:region.cells) {
                if (offset<0 || !exact_pointer_cell(cell)) continue;
                const auto width=size(cell.type);
                const Address slot{AddressKind::Region,id,{offset,offset}};
                if (!width || *width<=0 || !covered(state,region,slot,*width)) continue;
                const auto object=region.objects.find(offset);
                const bool exact_object=object!=region.objects.end() &&
                    same_object_type(object->second,cell.type) &&
                    region.scalar_lifetimes.contains(offset) && !region.ended_objects.contains(offset);
                const bool initialized_prefix=region.typed_prefix &&
                    same_object_type(region.typed_prefix->type,cell.type) &&
                    offset%*width==0 && typed_prefix_covers(state,region,slot,*width) &&
                    typed_prefix_initialized(state,region,slot,*width);
                if (exact_object || initialized_prefix) base_edge(cell.value);
            }
        }
    }
    for (auto& [id, region] : state.regions) {
        if (region.owner_frame != frame) continue;
        if (region.kind == RegionKind::Stack) {
            if (!terminated && ((region.placement_object && region.alive==Liveness::Live) || region.declared_bytes || region.has_objects()))
                undestroyed(span,state,id,"scope exit leaves a placement-constructed object alive");
            if (region.storage_frame==frame) region.storage_ended=true;
            end_stack(state,id,span);
        } else if ((region.kind==RegionKind::External || (region.kind==RegionKind::Resource && region.alive==Liveness::Live)) && !terminated) {
            const auto denotes_base=[&](const Value& value) {
                return !value.type.reference_access && value.address.kind==AddressKind::Region && value.address.region==id &&
                    value.address.offset.exact() && value.address.offset.low==0 && !value.address.offset_symbol;
            };
            // A live pointer stored in an enclosing object's field transports
            // the destruction debt to its owner; merely storing into a local
            // about to die cannot discharge it.
            const auto returned_region=[&](auto&& self,const Value& value)->bool {
                if (denotes_base(value)) return true;
                if (value.payload && self(self,*value.payload)) return true;
                if (value.record_elements) for (const auto& [index,member]:*value.record_elements)
                    if (self(self,member)) return true;
                if (value.array_elements) for (const auto& [index,element]:*value.array_elements)
                    if (self(self,element)) return true;
                return false;
            };
            bool transfer=returned_region(returned_region,*transferred) || rooted_resource_transfers.contains(id);
            bool global_transfer=false;
            for (const auto& [other_id,other]:state.regions) {
                if (other.alive!=Liveness::Live) continue;
                const bool global=other.kind==RegionKind::Global;
                // The independently checked operation can transfer an
                // allocation to a live writable caller-supplied output slot.
                // Closed execution must establish its actual surviving
                // storage rather than treating an arbitrary pointer as owner.
                const bool incoming=state.infer_requirements && other.kind==RegionKind::Parameter &&
                    other.parameter && !other.read_only && !other.discarded_range && !other.foreign_consumed;
                const bool output_payload=returned_failure_regions.contains(other_id);
                if (!output_payload && !global && !incoming && (!caller || other.kind!=RegionKind::Stack || other.owner_frame==frame)) continue;
                for (const auto& [offset,cell]:other.cells) if (!cell.type.reference_access && (output_payload?returned_region(returned_region,cell.value):denotes_base(cell.value))) {
                    transfer=true;
                    global_transfer|=global;
                }
            }
            if (transfer) {
                region.owner_frame=global_transfer?0:caller;
                const auto reown=[&](auto&& self,Id child)->void {
                    auto& object=state.regions.at(child);object.owner_frame=region.owner_frame;
                    for (const auto& [slot,field]:object.fields) self(self,field);
                };
                for (const auto& [offset,child]:region.object_regions) reown(reown,child);
                if (region.kind==RegionKind::Resource) state.effects.push_back("transfer ownership of " + describe_region(state,id));
                if (region.declared_bytes) state.effects.push_back("transfer constructed byte lifetime obligation of " + describe_region(state,id));
            } else if (region.declared_bytes || region.has_objects())
                undestroyed(span,state,id,"scope exit leaves constructed byte lifetimes undiscarded");
            else if (region.kind==RegionKind::Resource) overwritten_resource(span,state,id,"scope exit leaves an owned resource unreleased: " + describe_region(state,id));
        }
    }
    if (!terminated) for (auto& [symbol,resource]:state.native_scalar_resources) {
        if (!resource.live || resource.owner_frame!=frame) continue;
        const auto contains=[&](auto&& self,const Value& value)->bool {
            if (value.symbol==symbol) return true;
            if (value.payload && self(self,*value.payload)) return true;
            if (value.record_elements) for (const auto& [slot,member]:*value.record_elements) if (self(self,member)) return true;
            if (value.array_elements) for (const auto& [slot,member]:*value.array_elements) if (self(self,member)) return true;
            return false;
        };
        bool transfer=contains(contains,result),global_transfer=false;
        for (const auto& [id,region]:state.regions) if (region.alive==Liveness::Live &&
            (returned_failure_regions.contains(id) || region.kind==RegionKind::Global || (caller && region.owner_frame!=frame && (region.kind==RegionKind::Stack || region.kind==RegionKind::Resource)))) {
            for (const auto& [offset,cell]:region.cells) if (contains(contains,cell.value)) {
                transfer=true;global_transfer|=region.kind==RegionKind::Global;
            }
        }
        if (!transfer) fail(span,"scope exit leaves an owned native scalar resource unreleased");
        resource.owner_frame=global_transfer?0:caller;
        state.effects.push_back("transfer native scalar resource ownership");
    }
    const auto* exiting=call_stack.empty()?nullptr:program.find(call_stack.back());
    if (!state.running_program && !terminated && caller==0 && exiting && identifiers.find(exiting->name)=="main")
        for (const auto& [id,region]:state.regions) if (region.declared_bytes || region.has_objects())
            undestroyed(span,state,id,"normal program boundary leaves a construction obligation outstanding");
    if (transferred->type.reference_access && transferred->address.kind == AddressKind::Region &&
        state.regions.at(transferred->address.region).alive == Liveness::Dead)
        fail(span,"returned reference designates an ended lifetime");
}

std::optional<ScalarContract> Engine::infer_scalar_contract(const Function& fn,const std::vector<Value>& args,
    const std::vector<Outcome>& outcomes) const {
    // Leaf code with value-only scalar inputs cannot affect external memory.
    // Explicitly exclude every IR operation that could convey a pointer,
    // call an opaque body, access global state or change a foreign lifetime.
    const auto value_type=[&](Type type) {return !type.pointer_depth && !type.reference_access && scalar_contract_domain(builtin(type)).has_value();};
    if (!fn.exported || fn.external || fn.inline_imported || fn.meta_inline || fn.native_extern || fn.c_variadic || !fn.function_abi.empty() ||
        !value_type(fn.return_type) || fn.parameters.size()>16 || outcomes.empty() || outcomes.size()>128 || !fn.lifetime_transitions.empty()) return {};
    for (const auto& parameter:fn.parameters) if (!value_type(parameter.type)) return {};
    for (const auto& event:fn.lifetime_ends) if (event.relocation_destination || (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return {};
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
        switch (ins.kind) {
        case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::Parameter:case I::Kind::ZeroInitialize:
        case I::Kind::Load:case I::Kind::Store:
            if (!value_type(ins.type)) return {};
            break;
        case I::Kind::Conversion:case I::Kind::Binary:
            if (!value_type(ins.type) || !value_type(ins.operand_type)) return {};
            break;
        case I::Kind::Allocate:
            if (ins.boolean || !value_type(ins.operand_type) || ins.type.pointer_depth!=1) return {};
            break;
        default:return {};
        }
    }
    return project_scalar_contract(fn,args,outcomes);
}

std::optional<ScalarContract> Engine::project_scalar_contract(const Function& fn,const std::vector<Value>& args,
    const std::vector<Outcome>& outcomes) const {
    ScalarContract contract;contract.result=builtin(fn.return_type);
    if (!scalar_contract_domain(contract.result) || args.size()!=fn.parameters.size() ||
        fn.parameters.size()>16 || outcomes.empty() || outcomes.size()>128) return {};
    for (const auto& parameter:fn.parameters) {
        if (parameter.type.pointer_depth || parameter.type.reference_access || !scalar_contract_domain(builtin(parameter.type))) return {};
        contract.parameters.push_back(builtin(parameter.type));
    }
    for (const auto& outcome:outcomes) {
        if (outcome.terminated || !outcome.state().requirements.empty() || outcome.result.type!=fn.return_type) return {};
        const auto range=outcome.state().interval(outcome.result);
        if (!range.bounded()) return {};
        ScalarCase branch;branch.result={range.low,range.high};
        for (usize index=0;index<args.size();++index) {
            const auto input=outcome.state().interval(args[index]);
            if (!input.bounded()) return {};
            branch.arguments.push_back({input.low,input.high});
            if (args[index].symbol && args[index].symbol==outcome.result.symbol && contract.parameters[index]==contract.result)
                branch.result_argument=index;
        }
        contract.cases.push_back(std::move(branch));
    }
    if (!scalar_contract_total(contract)) return {};
    return contract;
}

std::vector<Outcome> Engine::imported_scalar_call(const Function& fn,const ScalarContract& contract,State state,
    const std::vector<Value>& args,SourceSpan span) {
    if (fn.function_abi.size() || fn.native_extern || fn.c_variadic || fn.return_type.pointer_depth || fn.return_type.reference_access ||
        builtin(fn.return_type)!=contract.result || args.size()!=contract.parameters.size() || fn.parameters.size()!=args.size() ||
        primitives.contains(fn.id.index())) fail(span,"inferred CBI scalar contract does not match the call signature");
    for (usize index=0;index<args.size();++index) {
        const auto type=fn.parameters[index].type;
        if (type.pointer_depth || type.reference_access || builtin(type)!=contract.parameters[index])
            fail(span,"inferred CBI scalar contract does not match the parameter type");
    }
    if (state.child_first_id || state.has_children()) fail(span,"imported transitions during concurrent execution are not yet modeled");
    std::vector<Outcome> outcomes;
    for (const auto& branch:contract.cases) {
        budget(span);
        auto path=state;
        bool possible=true;
        for (usize index=0;index<args.size();++index) {
            const auto known=path.interval(args[index]);
            const auto constraint=branch.arguments[index];
            Interval intersection{known.low_known?std::max(known.low,constraint.low):constraint.low,
                known.high_known?std::min(known.high,constraint.high):constraint.high};
            if (intersection.low>intersection.high) {possible=false;break;}
            if (args[index].symbol && !path.narrow_interval(args[index].symbol,intersection)) {possible=false;break;}
        }
        if (!possible) continue;
        Value result;
        if (branch.result_argument) result=args[*branch.result_argument];
        else {result.type=fn.return_type;result.range={branch.result.low,branch.result.high};result=path.remember(result);}
        path.effects.push_back("apply inferred CBI value transition for "+std::string(identifiers.find(fn.name)));
        outcomes.push_back({std::move(path),std::move(result)});
    }
    if (outcomes.empty()) fail(span,"no inferred CBI scalar transition covers the caller state");
    return outcomes;
}

bool Engine::byte_wrapper(const Function& fn) const {
    if (!static_contracts || !fn.exported || fn.external || fn.meta_inline || fn.inline_imported || fn.native_extern || fn.c_variadic ||
        !fn.function_abi.empty() || !fn.lifetime_transitions.empty() || fn.parameters.size()>16 ||
        fn.return_type.pointer_depth || fn.return_type.reference_access) return false;
    const auto result=builtin(fn.return_type);
    if (result!=K::kw_void && result!=K::kw_i32 && result!=K::kw_bool) return false;
    const auto integral=[&](Type type) {
        if (type.pointer_depth || type.reference_access) return false;
        const auto* cls=program.find(type.class_type);
        if (!cls || cls->scoped_enum || cls->unscoped_enum) return false;
        switch (builtin(type)) {
        case K::kw_bool:case K::kw_i08:case K::kw_i16:case K::kw_i32:case K::kw_i64:
        case K::kw_u08:case K::kw_u16:case K::kw_u32:case K::kw_u64:case K::kw_usize:return true;
        default:return false;
        }
    };
    const auto argument_type=[&](Type type) {
        if (!type.pointer_depth) return integral(type);
        if (type.pointer_depth!=1 || type.reference_access) return false;
        type.remove_pointers();return builtin(type)==K::kw_void;
    };
    for (const auto& parameter:fn.parameters) if (!argument_type(parameter.type)) return false;
    for (const auto& event:fn.lifetime_ends) if (event.relocation_destination || (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return false;
    std::set<usize> locals;
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
        if (ins.kind==I::Kind::Allocate) {
            if (ins.boolean || !argument_type(ins.operand_type) || !ins.result) return false;
            locals.insert(ins.result.index());
        }
    // A summary must describe every reachable return, not silently omit
    // an execution that loops or terminates before performing its effect.
    using T=Function::BasicBlock::Terminator::Kind;
    std::set<usize> visiting,visited;
    const auto acyclic=[&](auto&& self,Function::BasicBlock::ID id)->bool {
        if (!id || id.index()>=fn.blocks.size()) return false;
        if (visited.contains(id.index())) return true;
        if (!visiting.insert(id.index()).second) return false;
        const auto& term=fn.blocks.at(id.index()).terminator;
        const bool ok=term.kind==T::Return ||
            (term.kind==T::Branch && self(self,term.target)) ||
            (term.kind==T::ConditionalBranch && self(self,term.target) && self(self,term.alternate_target));
        visiting.erase(id.index());if (ok) visited.insert(id.index());
        return ok;
    };
    if (fn.blocks.empty() || !acyclic(acyclic,fn.blocks.front().id)) return false;
    // Source-backed native representation contracts can participate in
    // the same producer-verified wrapper summaries as legacy primitives.
    // Recognize only a closed straight-line observation/effect body: no
    // abstract memory/global fields, branches or extra helpers may silently
    // disappear from the exported byte summary.
    const auto source_representation=[&](const Function& model) {
        if (!model.external || !model.abstract_contract || model.blocks.size()!=1 || model.blocks.front().terminator.kind!=T::Return) return false;
        usize observations=0,effects=0;
        std::set<usize> model_locals;
        for (const auto& ins:model.blocks.front().instructions) {
            switch (ins.kind) {
            case I::Kind::Allocate:
                if (ins.boolean || !argument_type(ins.operand_type) || !ins.result) return false;
                model_locals.insert(ins.result.index());break;
            case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::NullPointer:case I::Kind::ZeroInitialize:
                if (!argument_type(ins.type)) return false;
                break;
            case I::Kind::Load:case I::Kind::Store:
                if (!argument_type(ins.type) || ins.arguments.empty() || !model_locals.contains(ins.arguments.front().index())) return false;
                break;
            case I::Kind::Call: {
                if (ins.callee==model.id) {++observations;break;}
                const auto* called=program.find(ins.callee);
                if (!called || called->function_abi!=core::intrinsic_binding || !ins.boolean) return false;
                const auto operation=core::find_intrinsic(identifiers.find(called->name));
                if (operation!=core::Intrinsic::AbstractObserveCopy && operation!=core::Intrinsic::AbstractObserveFill &&
                    operation!=core::Intrinsic::AbstractObserveCompare) return false;
                ++effects;break;
            }
            default:return false;
            }
        }
        return observations==1 && effects==1;
    };
    usize calls=0;
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
        switch(ins.kind) {
        case I::Kind::Allocate:break;
        case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:case I::Kind::NullPointer:
            if (!argument_type(ins.type)) return false;
            break;
        case I::Kind::Load:case I::Kind::Store:
            if (!argument_type(ins.type) || ins.arguments.empty() || !locals.contains(ins.arguments.front().index())) return false;
            break;
        case I::Kind::Conversion:
            if (!integral(ins.type) || !integral(ins.operand_type)) return false;
            break;
        case I::Kind::Binary:
            if (!integral(ins.type) || !integral(ins.operand_type) || (ins.operation!=K::punc_equalequal && ins.operation!=K::punc_exclamationequal)) return false;
            break;
        case I::Kind::Call: {
            const auto at=primitives.find(ins.callee.index());
            if (at==primitives.end()) {
                const auto* callee=program.find(ins.callee);
                if (!callee || !source_representation(*callee)) return false;
            } else if (!at->second.conditions.empty() ||
                (at->second.kind!=Primitive::Kind::Copy && at->second.kind!=Primitive::Kind::Fill && at->second.kind!=Primitive::Kind::CompareBytes)) return false;
            ++calls;break;
        }
        default:return false;
        }
    }
    return calls==1;
}

// Extract at most two paths of an actual source byte wrapper. This uses the
// existing closed byte-wrapper classifier, but deliberately does *not* apply
// its serialized CBI contract locally: doing so could drop native borrow,
// alias/interference, and return correlations. The executable plan retains
// source instructions and the real native callee. Only proved nonescaping
// scalar scratch slots are eliminated, separately on each static path.
const Engine::ByteReplayPlan* Engine::byte_replay_plan(const Function& fn) {
    if (!static_contracts || !fn.id || program.find(fn.id)!=&fn || !fn.exported ||
        fn.external || fn.abstract_contract || fn.program_lifetime_helper || fn.id==test_entry ||
        fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_void ||
        fn.blocks.empty() || fn.blocks.size()>8) return nullptr;
    if (auto found=byte_replay_plans.find(fn.id.index());found!=byte_replay_plans.end())
        return found->second?&*found->second:nullptr;
    auto [slot,inserted]=byte_replay_plans.emplace(fn.id.index(),std::nullopt);
    if (!byte_wrapper(fn)) return nullptr;
    usize branches=0,instructions=fn.lifetime_ends.size();
    for (const auto& block:fn.blocks) {
        branches+=block.terminator.kind==Term::Kind::ConditionalBranch;
        instructions+=block.instructions.size();
    }
    if (branches>1 || instructions>256) return nullptr;
    struct Local { Type type; bool live{true}; intermediate::Value::ID value; };
    struct Scratch { std::map<usize,Local> locals; std::map<usize,Type> values; };
    ByteReplayPlan plan;
    std::set<usize> visiting;
    const auto compile=[&](auto&& self,Function::BasicBlock::ID id,Scratch scratch)->std::optional<usize> {
        if (!id || id.index()>=fn.blocks.size() || plan.blocks.size()>=16 ||
            !visiting.insert(id.index()).second) return {};
        struct Pop { std::set<usize>& ids;usize id;~Pop(){ids.erase(id);} } pop{visiting,id.index()};
        const auto& block=fn.blocks[id.index()];
        const auto index=plan.blocks.size();
        plan.blocks.emplace_back();
        ByteReplayBlock compiled;
        compiled.term=&block.terminator;
        const auto available=[&](intermediate::Value::ID value){return value && scratch.values.contains(value.index());};
        const auto define=[&](const I& ins) {
            return ins.result && !scratch.locals.contains(ins.result.index()) &&
                scratch.values.emplace(ins.result.index(),ins.type).second;
        };
        for (usize at=0;at<=block.instructions.size();++at) {
            for (const auto& event:fn.lifetime_ends) if (event.block==block.id && event.before_instruction==at) {
                if (event.relocation_destination || !event.address || event.member_index ||
                    (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return {};
                const auto local=scratch.locals.find(event.address.index());
                if (local==scratch.locals.end() || !local->second.live) return {};
                local->second.live=false;++compiled.elided;
            }
            if (at==block.instructions.size()) break;
            const auto& ins=block.instructions[at];
            if (ins.kind==I::Kind::Allocate) {
                auto element=ins.type;
                if (!element.pointer_depth) return {};
                element.remove_pointers();
                if (!ins.result || ins.boolean || !scalar(ins.operand_type) || !size(ins.operand_type) ||
                    !same_object_type(element,ins.operand_type) || scratch.values.contains(ins.result.index()) ||
                    !scratch.locals.emplace(ins.result.index(),Local{ins.operand_type}).second) return {};
                ++compiled.elided;continue;
            }
            if (ins.kind==I::Kind::Load || ins.kind==I::Kind::Store) {
                if (ins.arguments.empty() || !ins.arguments.front()) return {};
                const auto local=scratch.locals.find(ins.arguments.front().index());
                if (local==scratch.locals.end() || !local->second.live || !same_object_type(local->second.type,ins.type)) return {};
                auto& cell=local->second;
                if (ins.kind==I::Kind::Store) {
                    if (ins.result || ins.arguments.size()!=2 || !available(ins.arguments[1]) ||
                        !same_object_type(scratch.values.at(ins.arguments[1].index()),ins.type)) return {};
                    cell.value=ins.arguments[1];
                } else {
                    if (ins.arguments.size()!=1 || !cell.value || !define(ins)) return {};
                    compiled.actions.push_back({&ins,cell.value});
                }
                ++compiled.elided;continue;
            }
            // No scratch address may reach the branch, native call or any
            // other operation. Values preserve their original symbol and
            // provenance when a compiler temporary is forwarded.
            for (auto arg:ins.arguments) if (!available(arg)) return {};
            switch (ins.kind) {
            case I::Kind::Parameter:
                if (ins.parameter_index>=fn.parameters.size() || ins.type!=fn.parameters[ins.parameter_index].type ||
                    !ins.arguments.empty()) return {};
                break;
            case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:case I::Kind::NullPointer:
            case I::Kind::Conversion:case I::Kind::Binary:
                if (!scalar(ins.type)) return {};
                break;
            case I::Kind::Call: {
                const auto* callee=program.find(ins.callee);
                if (!callee || !callee->external || ins.arguments.size()!=callee->parameters.size() ||
                    !same_object_type(ins.type,callee->return_type)) return {};
                for (usize i=0;i<ins.arguments.size();++i)
                    if (callee->parameters[i].type.reference_access ||
                        !same_object_type(scratch.values.at(ins.arguments[i].index()),callee->parameters[i].type)) return {};
                break;
            }
            default:return {};
            }
            // The retained representation ABI may return a discarded
            // pointer (including void*) even though its Cinnabar wrapper
            // returns void. Replay that call regardless; only a present
            // result register becomes available to later source operations.
            if (ins.kind!=I::Kind::Call || ins.result) {
                if (!define(ins)) return {};
            }
            compiled.actions.push_back({&ins,{}});
        }
        const auto& term=block.terminator;
        switch (term.kind) {
        case Term::Kind::Return:
            if (term.value) return {};
            break;
        case Term::Kind::Branch: {
            auto next=self(self,term.target,std::move(scratch));
            if (!next) return {};
            compiled.target=*next;break;
        }
        case Term::Kind::ConditionalBranch: {
            if (!available(term.condition) || builtin(scratch.values.at(term.condition.index()))!=K::kw_bool) return {};
            auto yes=self(self,term.target,scratch);
            auto no=self(self,term.alternate_target,std::move(scratch));
            if (!yes || !no) return {};
            compiled.target=*yes;compiled.alternate=*no;break;
        }
        default:return {};
        }
        plan.blocks[index]=std::move(compiled);
        return index;
    };
    const auto entry=compile(compile,fn.blocks.front().id,Scratch{});
    if (!entry || *entry!=0) return nullptr;
    slot->second=std::move(plan);++byte_replay_builds;
    return &*slot->second;
}

std::vector<Outcome> Engine::apply_byte_replay(const Function& fn,const ByteReplayPlan& plan,
    State state,const std::vector<Value>& args,Id caller_frame,SourceSpan span) {
    budget(span);
    if (args.size()!=fn.parameters.size() || plan.blocks.empty() ||
        std::find(call_stack.begin(),call_stack.end(),fn.id)!=call_stack.end())
        fail(span,"byte forwarding plan requires a complete nonrecursive call");
    contextual_calls.insert(fn.id.index());
    call_stack.push_back(fn.id);
    struct Pop { std::vector<Function::ID>& stack;~Pop(){stack.pop_back();} } pop{call_stack};
    Frame frame;frame.id=state.fresh();frame.arguments=args;
    check_call_inputs(fn,state,args,span);
    const auto frame_id=frame.id;
    struct Resume { State state;Frame frame;usize block{},action{};bool resumed_call{}; };
    std::vector<std::variant<Resume,Outcome>> pending;
    std::vector<Outcome> completed;
    pending.emplace_back(Resume{std::move(state),std::move(frame)});
    ++byte_replay_uses;
    while (!pending.empty()) {
        auto next=std::move(pending.back());pending.pop_back();
        if (auto* leaf=std::get_if<Outcome>(&next)) {completed.push_back(std::move(*leaf));continue;}
        auto path=std::move(std::get<Resume>(next));
        if (path.resumed_call) ++paths;
        for (;;) {
            if (path.block>=plan.blocks.size()) fail(span,"byte forwarding plan lost its checked source block");
            const auto& block=plan.blocks[path.block];
            if (!path.action) {budget(block.term->span);byte_replay_elided+=block.elided;}
            if (path.action<block.actions.size()) {
                const auto& action=block.actions[path.action++];
                const auto& ins=*action.instruction;
                budget(ins.span);
                if (action.forwarded) {
                    auto value=lookup(path.frame,action.forwarded);value.type=ins.type;
                    assign(path.frame,ins.result,std::move(value));
                    continue;
                }
                if (ins.kind!=I::Kind::Call) {
                    instruction(fn,ins,path.state,path.frame);continue;
                }
                const auto* callee=program.find(ins.callee);
                if (!callee) fail(ins.span,"byte forwarding plan lost its checked native binding");
                std::vector<Value> actual;
                for (auto argument:ins.arguments) actual.push_back(lookup(path.frame,argument));
                // Use the ordinary foreign/abstract call route, not a
                // reconstructed byte effect. All capability, native borrow,
                // interference, return and diagnostic checks remain intact.
                guard_native_stack(ins.span);
                auto outcomes=call(*callee,std::move(path.state),actual,frame_id,ins.span);
                if (outcomes.empty()) break;
                for (usize i=outcomes.size();i>1;--i) {
                    auto& outcome=outcomes[i-1];
                    if (outcome.terminated) pending.emplace_back(std::move(outcome));
                    else {
                        auto branch=path.frame;
                        assign(branch,ins.result,std::move(outcome.result));
                        pending.emplace_back(Resume{std::move(outcome.state()),std::move(branch),path.block,path.action,true});
                    }
                }
                auto& first=outcomes.front();
                if (first.terminated) {completed.push_back(std::move(first));break;}
                path.state=std::move(first.state());
                assign(path.frame,ins.result,std::move(first.result));
                continue;
            }
            const auto& term=*block.term;
            if (term.kind==Term::Kind::Return) {
                completed.push_back({std::move(path.state),{},false,term.span});break;
            }
            if (term.kind==Term::Kind::Branch) {path.block=block.target;path.action=0;continue;}
            if (term.kind!=Term::Kind::ConditionalBranch) fail(term.span,"invalid byte forwarding terminator");
            auto condition=lookup(path.frame,term.condition);
            if (const auto known=path.state.interval(condition);known.exact()) {
                path.block=known.low!=0?block.target:block.alternate;path.action=0;continue;
            }
            auto left=path.state;
            const bool yes=assume(left,condition,true,term.span);
            const bool no=assume(path.state,condition,false,term.span);
            if (yes && no) {
                ++paths;
                pending.emplace_back(Resume{std::move(path.state),path.frame,block.alternate,0,false});
                path.state=std::move(left);path.block=block.target;path.action=0;continue;
            }
            if (!yes && !no) break;
            if (yes) {path.state=std::move(left);path.block=block.target;}
            else path.block=block.alternate;
            path.action=0;
        }
    }
    // Match ordinary invoke: leaf checking and frame cleanup happen only
    // after the full ordered body exploration has completed.
    for (auto& outcome:completed) {
        check_call_result(fn,outcome,frame_id);
        leave_frame(outcome.state(),frame_id,caller_frame,outcome.result,
            outcome.exit_span.file?outcome.exit_span:fn.span,outcome.terminated);
    }
    return completed;
}

std::optional<ByteContract> Engine::infer_byte_contract(const Function& fn,const std::vector<Value>& args,
    const std::vector<Outcome>& outcomes) const {
    if (!byte_wrapper(fn) || outcomes.empty() || outcomes.size()>2) return {};
    ByteContract contract;contract.result=builtin(fn.return_type);
    for (const auto& parameter:fn.parameters) {
        auto type=parameter.type;const bool pointer=type.pointer_depth!=0,writable=type.mutable_pointee();
        if (pointer) type.remove_pointers();
        contract.parameters.push_back({builtin(type),pointer,writable});
    }
    const Outcome* active=nullptr;const Outcome* zero=nullptr;
    for (const auto& outcome:outcomes) {
        if (outcome.terminated || outcome.state().inferred_byte_effects.size()>1) return {};
        if (outcome.state().inferred_byte_effects.empty()) {if (zero || !outcome.state().requirements.empty()) return {};zero=&outcome;}
        else {if (active) return {};active=&outcome;}
    }
    if (!active) return {};
    contract.effect=active->state().inferred_byte_effects.front();
    if (contract.effect.kind==ByteEffect::Kind::Fill) contract.effect.second=contract.parameters.size();
    if (contract.effect.count>=args.size()) return {};
    contract.skip_zero=zero!=nullptr;
    // The only allowed path discriminator is the count. Validate that the
    // two boxes cover the full unsigned domain (or one unguarded path).
    for (usize index=0;index<args.size();++index) {
        if (args[index].type.pointer_depth) continue;
        const auto original=args[index].range;
        auto wanted=original;
        if (index==contract.effect.count && zero) wanted.low=1;
        if (active->state().interval(args[index])!=wanted) return {};
        if (zero) {
            if (index==contract.effect.count) wanted=Interval::constant(0);else wanted=original;
            if (zero->state().interval(args[index])!=wanted) return {};
        }
    }
    if (zero && contract.result!=K::kw_void) {
        const auto result=zero->state().interval(zero->result);if (!result.exact()) return {};
        contract.zero_result=result.low;
    }
    if (!valid_byte_contract(contract)) return {};
    return contract;
}

std::vector<Outcome> Engine::imported_byte_call(const Function& fn,const ByteContract& contract,State state,
    const std::vector<Value>& args,Id caller_frame,SourceSpan span) {
    if (state.child_first_id || state.has_children()) fail(span,"imported byte transition during concurrent execution requires interference proof");
    if (!valid_byte_contract(contract) || !fn.function_abi.empty() || fn.native_extern || fn.c_variadic || primitives.contains(fn.id.index()) ||
        fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=contract.result || args.size()!=contract.parameters.size() || fn.parameters.size()!=args.size())
        fail(span,"inferred CBI byte contract does not match the call signature");
    for (usize i=0;i<args.size();++i) {
        auto type=fn.parameters[i].type;const auto expected=contract.parameters[i];
        if (type.reference_access || type.pointer_depth!=(expected.pointer?1:0) || type.mutable_pointee()!=expected.writable)
            fail(span,"inferred CBI byte contract does not match the parameter type");
        if (type.pointer_depth) type.remove_pointers();
        if (builtin(type)!=expected.builtin) fail(span,"inferred CBI byte contract does not match the parameter type");
    }
    const auto& length=args[contract.effect.count];const auto range=state.interval(length);
    if (!range.low_known || range.low<0) fail(span,"inferred CBI byte operation requires a nonnegative count");
    std::vector<Outcome> results;
    if (contract.skip_zero && range.low==0) {
        auto zero=state;
        if (length.symbol) zero.set_interval(length.symbol,Interval::constant(0));
        Value result;
        if (contract.zero_result) {result.type=fn.return_type;result.range=Interval::constant(*contract.zero_result);result=zero.remember(result);}
        results.push_back({std::move(zero),std::move(result)});
        if (range.exact()) return results;
        if (length.symbol) {auto positive=range;positive.low=1;state.set_interval(length.symbol,positive);}
    }
    Primitive primitive;primitive.address_parameter=contract.effect.first;primitive.source_parameter=contract.effect.second;
    primitive.extent_parameter=contract.effect.count;primitive.may_overlap=contract.effect.overlap;
    primitive.kind=contract.effect.kind==ByteEffect::Kind::Copy?Primitive::Kind::Copy:
        contract.effect.kind==ByteEffect::Kind::Fill?Primitive::Kind::Fill:Primitive::Kind::CompareBytes;
    auto operands=args;
    if (primitive.kind==Primitive::Kind::Fill) {
        Value value;value.type={program.find_builtin(K::kw_i32)->id};
        value.range=contract.effect.fill_literal?Interval::constant(*contract.effect.fill_literal):Interval{0,255};
        value=state.remember(value);primitive.source_parameter=operands.size();operands.push_back(value);
    }
    Function effect_fn=fn;
    effect_fn.return_type={program.find_builtin(primitive.kind==Primitive::Kind::CompareBytes?K::kw_i32:K::kw_void)->id};
    guard_native_stack(span);
    auto paths=apply_primitive(effect_fn,primitive,std::move(state),operands,caller_frame,span);
    for (auto& path:paths) {
        Value result;
        // The wrapper's actual return expression may transform the primitive
        // status. Only the exact zero case was certified; retain its full type
        // domain in the nonzero case rather than claiming extra facts.
        if (contract.result!=K::kw_void) {result.type=fn.return_type;result.range=numeric_type_range(result.type);result=path.state().remember(result);}
        path.state().effects.push_back("apply inferred CBI byte transition for "+std::string(identifiers.find(fn.name)));
        results.push_back({std::move(path.state()),std::move(result)});
    }
    return results;
}

void Engine::check_call_inputs(const Function& fn,State& state,const std::vector<Value>& args,SourceSpan call_span) {
    // The implicit class receiver is an address in the ABI, but a
    // designated object in the source language. Even an empty method needs
    // that lifetime; its body need not happen to access a member.
    if (!args.empty() && identifiers.find(fn.parameters.front().name)=="this") {
        auto type=fn.parameters.front().type;
        if (type.pointer_depth==1) {
            type.remove_pointers();type.reference_access=0;
            if (record(type)) access(state,args.front(),type,!fn.readonly_receiver,call_span);
        }
    }
    // References require live storage even before their first use.
    for (usize index = 0; index < args.size(); ++index) {
        if (!fn.parameters[index].type.reference_access) continue;
        auto type = fn.parameters[index].type;
        type.remove_pointers(); type.reference_access = 0;
        access(state,args[index],type,fn.parameters[index].type.reference_access == 2,call_span,AccessMode::Binding);
    }
}

void Engine::check_call_result(const Function& fn,Outcome& outcome,Id frame_id) {
    if (fn.return_type.reference_access) {
        auto type = fn.return_type;
        type.remove_pointers(); type.reference_access = 0;
        if (!outcome.terminated) {
            access(outcome.state(),outcome.result,type,fn.return_type.reference_access == 2,fn.span,AccessMode::Binding);
            outcome.result=bind_scalar_lifetime(outcome.state(),std::move(outcome.result),type);
        }
    } else if (!outcome.terminated && fn.return_type.pointer_depth &&
        outcome.result.address.kind==AddressKind::Region &&
        outcome.state().regions.at(outcome.result.address.region).owner_frame!=frame_id) {
        // A typed pointer borrowed from pre-existing storage (for
        // example a member accessor) designates the extant object, not
        // an owning allocation result or a freshly obtained backing.
        auto type=fn.return_type;type.remove_pointers();type.reference_access=0;
        outcome.result=bind_scalar_lifetime(outcome.state(),std::move(outcome.result),type);
    }
}

// A trusted provider explicitly claims its native observation does not
// dispatch callbacks or retain its checked C string argument. The exact
// supported strlen ABI and ordered proof body are also required; a name
// or ordinary read/length guarantee alone never confers this effect.
bool Engine::exact_thread_dpi_context(const Function& fn) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!="SetThreadDpiAwarenessContext" || !fn.external || !fn.abstract_contract || fn.function_abi!="\"system\"" || fn.c_variadic || fn.dynamic_import ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || program.target_triple.find("windows")==std::string::npos || fn.parameters.size()!=1 ||
        fn.parameters[0].type!=fn.return_type || fn.return_type.pointer_depth!=1 || fn.return_type.reference_access || fn.return_type.mutable_pointee())
        return false;
    const auto* cls=program.find(fn.return_type.class_type);
    if (!cls || !cls->incomplete) return false;
    auto type_name=identifiers.find(cls->name);
    if (const auto sep=type_name.rfind("::");sep!=std::string_view::npos) type_name.remove_prefix(sep+2);
    return type_name=="desktop_dpi_context_t";
}

void Engine::require_thread_dpi_context(const State& state,const std::vector<Value>& args,SourceSpan span) const {
    if (args.size()!=1) fail(span,"native thread DPI change requires one exact opaque context argument");
    const auto& value=args[0];
    // The supported predefined per-monitor-v2 token is -4 sign-extended
    // to the actual native pointer width. No pointer provenance is added.
    const auto width=program.target_layout.pointer_size;
    if (value.address.kind==AddressKind::Unknown && value.integer_bits &&
        ((width==8 && *value.integer_bits==std::array<u64,2>{0xfffffffffffffffcULL,0}) ||
         (width==4 && *value.integer_bits==std::array<u64,2>{0xfffffffcULL,0}))) return;
    // Restoring an actual earlier native observation is also an opaque
    // context operation. The token need not be a valid current context;
    // the actual API result remains unknown including failure/null.
    if (value.address.kind==AddressKind::Region && !value.address.offset_symbol && !value.address.sum_member &&
        value.address.offset.exact() && value.address.offset.low==0) {
        const auto found=state.regions.find(value.address.region);
        if (found!=state.regions.end()) {
            const auto& region=found->second;
            if (region.native_thread_dpi_context && region.kind==RegionKind::External && region.requires_explicit_backing &&
                region.alive!=Liveness::Dead && region.nullness==Nullness::NonNull && !region.parent && !region.backing &&
                !region.occupant && !region.has_objects() && region.fields.empty() && !region.declared_bytes &&
                !region.typed_prefix && !region.borrowed_value && !region.terminated_string && !region.native_opaque &&
                !region.native_module_lease && !region.discarded_range && !region.foreign_consumed && !region.storage_ended &&
                !region.initialized_all && region.cells.empty() && region.symbolic_cells.empty() && region.initialized_ranges.empty() &&
                !region.object_type.class_type && !region.extent_symbol && !region.parameter) return;
        }
    }
    fail(span,"native thread DPI change requires predefined per-monitor-v2 or actual observed nonnull previous context token");
}

bool Engine::exact_system_arrow_query(const Function& fn) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!="LoadCursorW" || !fn.external || !fn.abstract_contract || fn.function_abi!="\"system\"" || fn.c_variadic || fn.dynamic_import ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || program.target_triple.find("windows")==std::string::npos || fn.parameters.size()!=2)
        return false;
    const auto opaque=[&](Type type,std::string_view role) {
        if (type.pointer_depth!=1 || type.reference_access || type.mutable_pointee()) return false;
        const auto* cls=program.find(type.class_type);
        if (!cls || !cls->incomplete) return false;
        auto type_name=identifiers.find(cls->name);
        if (const auto sep=type_name.rfind("::");sep!=std::string_view::npos) type_name.remove_prefix(sep+2);
        return type_name==role;
    };
    const auto ordinal=fn.parameters[1].type;
    return opaque(fn.parameters[0].type,"HINSTANCE_t") && opaque(fn.return_type,"HICON_t") &&
        ordinal.pointer_depth==1 && !ordinal.reference_access && !ordinal.mutable_pointee() &&
        builtin(Type{ordinal.class_type})==K::kw_wchar;
}

void Engine::require_system_arrow_query(const State& state,const std::vector<Value>& args,SourceSpan span) const {
    if (args.size()!=2 || state.observed_address_kind(args[0].address)!=AddressKind::Null ||
        args[1].address.kind!=AddressKind::Unknown || !args[1].integer_bits ||
        *args[1].integer_bits!=std::array<u64,2>{32512,0})
        fail(span,"native system-arrow query requires null module and exact predefined IDC_ARROW ordinal bits");
}

bool Engine::exact_nonretaining_strlen(const Function& fn) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!="strlen" || !fn.external || !fn.abstract_contract || fn.function_abi!="\"C\"" || fn.c_variadic || fn.dynamic_import ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || fn.parameters.size()!=1 || fn.blocks.empty() ||
        fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_usize)
        return false;
    auto input=fn.parameters[0].type;
    if (input.pointer_depth!=1 || input.reference_access || input.mutable_pointee()) return false;
    input.remove_pointers();
    if (builtin(input)!=K::kw_char) return false;
    usize stage=0;
    std::set<usize> visited;
    auto current=fn.blocks.front().id;
    while (current && current.index()<fn.blocks.size() && visited.insert(current.index()).second) {
        const auto& block=fn.blocks.at(current.index());
        for (const auto& ins:block.instructions) {
            if (ins.kind==I::Kind::Call) {
                if (ins.callee==fn.id) {
                    if (stage!=1 || !ins.result || ins.arguments.size()!=1) return false;
                    ++stage;continue;
                }
                const auto* helper=program.find(ins.callee);
                if (!helper || helper->function_abi!=core::intrinsic_binding || !ins.boolean || ins.result)
                    return false;
                const auto operation=core::find_intrinsic(identifiers.find(helper->name));
                if ((stage==0 && operation==core::Intrinsic::AbstractRequireNonretainingCStringRead && ins.arguments.size()==1) ||
                    (stage==2 && operation==core::Intrinsic::AbstractObserveCStringLength && ins.arguments.size()==2)) {
                    ++stage;continue;
                }
                return false;
            }
            switch (ins.kind) {
                case I::Kind::Parameter: case I::Kind::Allocate: case I::Kind::Load: case I::Kind::Store:
                case I::Kind::Conversion: case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::ZeroInitialize: break;
                default:return false;
            }
        }
        if (block.terminator.kind==Term::Kind::Return) return stage==3 && block.terminator.value;
        if (block.terminator.kind!=Term::Kind::Branch) return false;
        current=block.terminator.target;
    }
    return false;
}

// A trusted counted representation fill must explicitly claim that the
// exact native operation cannot dispatch callbacks or retain its destination.
// This effect is not represented by the existing byte-wrapper CBI summary:
// that classifier deliberately refuses the additional claim, retaining
// source replay instead of importing insufficient interference authority.
bool Engine::exact_nonretaining_memset(const Function& fn) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!="memset" || !fn.external || !fn.abstract_contract || fn.function_abi!="\"C\"" || fn.c_variadic || fn.dynamic_import ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || fn.parameters.size()!=3 || fn.blocks.empty()) return false;
    const auto mutable_void_pointer=[&](Type type) {
        if (type.pointer_depth!=1 || type.reference_access || !type.mutable_pointee()) return false;
        type.remove_pointers(); return builtin(type)==K::kw_void;
    };
    if (!mutable_void_pointer(fn.return_type) || !mutable_void_pointer(fn.parameters[0].type)) return false;
    const auto value=fn.parameters[1].type,count=fn.parameters[2].type;
    if (value.pointer_depth || value.reference_access || builtin(value)!=K::kw_i32 ||
        count.pointer_depth || count.reference_access || builtin(count)!=K::kw_usize) return false;
    usize stage=0;
    std::set<usize> visited;
    auto current=fn.blocks.front().id;
    while (current && current.index()<fn.blocks.size() && visited.insert(current.index()).second) {
        const auto& block=fn.blocks.at(current.index());
        for (const auto& ins:block.instructions) {
            if (ins.kind==I::Kind::Call) {
                if (ins.callee==fn.id) {
                    if (stage!=1 || !ins.result || ins.arguments.size()!=3) return false;
                    ++stage;continue;
                }
                const auto* helper=program.find(ins.callee);
                if (!helper || helper->function_abi!=core::intrinsic_binding || !ins.boolean || ins.result) return false;
                const auto op=core::find_intrinsic(identifiers.find(helper->name));
                if ((stage==0 && op==core::Intrinsic::AbstractRequireNonretainingFill && ins.arguments.size()==3) ||
                    (stage==2 && op==core::Intrinsic::AbstractObserveFill && ins.arguments.size()==4)) {++stage;continue;}
                return false;
            }
            switch (ins.kind) {
                case I::Kind::Parameter: case I::Kind::Allocate: case I::Kind::Load: case I::Kind::Store:
                case I::Kind::Conversion: case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::ZeroInitialize: break;
                default:return false;
            }
        }
        if (block.terminator.kind==Term::Kind::Return) return stage==3 && block.terminator.value;
        if (block.terminator.kind!=Term::Kind::Branch) return false;
        current=block.terminator.target;
    }
    return false;
}
// This explicit native claim is limited to the supported counted UTF-8
// conversion ABI. No ordinary conversion or read/write marker alone can
// authorize nonretention/non-dispatch while a WndProc is retained.
bool Engine::exact_nonretaining_utf8_conversion(const Function& fn) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!="MultiByteToWideChar" || !fn.external || !fn.abstract_contract || fn.function_abi!="\"system\"" ||
        fn.c_variadic || fn.dynamic_import || program.target_triple.find("windows")==std::string::npos ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || fn.parameters.size()!=6 || fn.blocks.empty() ||
        fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_i32)
        return false;
    const auto exact_value=[&](usize index,K kind){const auto t=fn.parameters[index].type;return !t.pointer_depth && !t.reference_access && builtin(t)==kind;};
    const auto exact_pointer=[&](usize index,K kind,bool writable) {
        auto t=fn.parameters[index].type;
        if (t.pointer_depth!=1 || t.reference_access || t.mutable_pointee()!=writable) return false;
        // builtin() deliberately returns none for pointer designations.
        t.remove_pointers();
        return builtin(t)==kind;
    };
    if (!exact_value(0,K::kw_u32) || !exact_value(1,K::kw_u32) || !exact_pointer(2,K::kw_char,false) ||
        !exact_value(3,K::kw_i32) || !exact_pointer(4,K::kw_wchar,true) || !exact_value(5,K::kw_i32) ||
        (program.target_layout.pointer_size!=4 && program.target_layout.pointer_size!=8)) return false;
    auto narrow=fn.parameters[2].type,wide=fn.parameters[4].type;narrow.remove_pointers();wide.remove_pointers();
    if (native_size(narrow)!=1 || native_size(wide)!=2) return false;
    usize requirements=0,observations=0,outputs=0;
    for (const auto& block:fn.blocks) {
        for (const auto& ins:block.instructions) {
            if (ins.kind==I::Kind::Call) {
                if (ins.callee==fn.id) {if (!ins.result || ins.arguments.size()!=6) return false;++observations;continue;}
                const auto* helper=program.find(ins.callee);
                if (!helper || helper->function_abi!=core::intrinsic_binding || !ins.boolean || ins.result) return false;
                switch (core::find_intrinsic(identifiers.find(helper->name))) {
                    case core::Intrinsic::AbstractRequireNonretainingUtf8Conversion: if (ins.arguments.size()!=6) return false;++requirements;break;
                    case core::Intrinsic::AbstractObserveElementOutput: if (ins.arguments.size()!=4) return false;++outputs;break;
                    default:return false;
                }
            } else switch (ins.kind) {
                case I::Kind::Parameter: case I::Kind::Allocate: case I::Kind::Load: case I::Kind::Store:
                case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::ZeroInitialize: case I::Kind::Conversion:
                case I::Kind::Binary: case I::Kind::NullPointer: break;
                default:return false;
            }
        }
        switch (block.terminator.kind) {
            case Term::Kind::Return: case Term::Kind::Branch: case Term::Kind::ConditionalBranch: break;
            default:return false;
        }
    }
    return requirements==1 && observations==1 && outputs>=1;
}

void Engine::require_nonretaining_utf8_conversion(State& state,const std::vector<Value>& args,SourceSpan span) {
    if (args.size()!=6) fail(span,"counted UTF-8 conversion requires all original arguments");
    const auto code=state.interval(args[0]),flags=state.interval(args[1]);
    const auto input=state.interval(args[3]),output=state.interval(args[5]);
    if (!code.exact() || code.low!=65001 || !flags.exact() || (flags.low!=0 && flags.low!=8) ||
        !input.low_known || input.low<=0 || !output.low_known || output.low<0)
        fail(span,"nonretaining conversion requires counted positive UTF-8 input and supported UTF-8 flags");
    require_native_elements(state,args[2],args[3],false,span);
    if (output.exact() && output.low==0) {
        if (state.observed_address_kind(args[4].address)!=AddressKind::Null)
            fail(span,"counted UTF-8 size query requires null destination");
    } else {
        if (output.low<=0) fail(span,"counted UTF-8 conversion requires a proven positive destination capacity");
        require_native_elements(state,args[4],args[5],true,span);
        require_native_disjoint(state,args[2],args[4],span);
    }
}

// The explicit effect is scoped to the default Microsoft CRT aligned heap,
// not an arbitrary allocator sharing that spelling. Changing the native new
// mode or hooks needs its own real transition; foreign implementations must
// honor the provider's declared default-CRT environment.
bool Engine::unsupported_crt_callback_configuration(const Function& fn) const {
    if (!fn.external || fn.function_abi!="\"C\"" || program.target_triple.find("windows")==std::string::npos) return false;
    auto matches=[](std::string_view name) {
        return name=="_set_new_mode" || name=="_set_new_handler" || name=="_CrtSetAllocHook" ||
            name=="_CrtSetReportHook" || name=="_CrtSetReportHook2" || name=="_CrtSetReportHookW2" ||
            name=="_set_invalid_parameter_handler" || name=="_set_thread_local_invalid_parameter_handler";
    };
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    return matches(name) || matches(fn.native_symbol);
}

bool Engine::exact_default_aligned_crt_effect(const Function& fn,bool releasing) const {
    auto name=identifiers.find(fn.name);
    if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
    if (name!=(releasing?"_aligned_free":"_aligned_malloc") || !fn.external || !fn.abstract_contract ||
        fn.function_abi!="\"C\"" || fn.c_variadic || fn.dynamic_import || program.target_triple.find("windows")==std::string::npos ||
        (!fn.native_symbol.empty() && fn.native_symbol!=name) || fn.parameters.size()!=(releasing?1:2) || fn.blocks.empty()) return false;
    const auto mutable_void_pointer=[&](Type type) {
        if (type.pointer_depth!=1 || type.reference_access || !type.mutable_pointee()) return false;
        type.remove_pointers(); return builtin(type)==K::kw_void;
    };
    if (releasing) {
        if (!mutable_void_pointer(fn.parameters[0].type) || fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_void) return false;
    } else {
        if (!mutable_void_pointer(fn.return_type)) return false;
        for (const auto& parameter:fn.parameters)
            if (parameter.type.pointer_depth || parameter.type.reference_access || builtin(parameter.type)!=K::kw_usize) return false;
    }
    usize requirements=0,native_observations=0,transitions=0;
    for (const auto& block:fn.blocks) {
        for (const auto& ins:block.instructions) {
            if (ins.kind==I::Kind::Call) {
                if (ins.callee==fn.id) {
                    if (bool(ins.result)==releasing || ins.arguments.size()!=fn.parameters.size()) return false;
                    ++native_observations;continue;
                }
                const auto* helper=program.find(ins.callee);
                if (!helper || helper->function_abi!=core::intrinsic_binding || !ins.boolean || ins.result ||
                    core::find_intrinsic(identifiers.find(helper->name))!=(releasing?core::Intrinsic::AbstractRequireDefaultAlignedCrtRelease:core::Intrinsic::AbstractRequireDefaultAlignedCrtAllocation) ||
                    ins.arguments.size()!=fn.parameters.size()) return false;
                ++requirements;
            } else if (ins.kind==(releasing?I::Kind::AbstractMemoryRemove:I::Kind::AbstractMemoryAdd)) {
                if (ins.field_index>=program.abstract_spaces.size() || identifiers.find(program.abstract_spaces[ins.field_index])!="runtime::aligned_heap" ||
                    ins.arguments.size()!=(releasing?1:3)) return false;
                ++transitions;
            } else switch (ins.kind) {
                case I::Kind::Parameter: case I::Kind::Allocate: case I::Kind::Load: case I::Kind::Store:
                case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::ZeroInitialize: case I::Kind::Conversion:
                case I::Kind::Binary: case I::Kind::NullPointer: break;
                default:return false;
            }
        }
        switch (block.terminator.kind) {
            case Term::Kind::Return: case Term::Kind::Branch: case Term::Kind::ConditionalBranch: break;
            default:return false;
        }
    }
    return requirements==1 && native_observations==1 && transitions==1;
}

void Engine::require_default_aligned_crt_effect(State& state,const std::vector<Value>& args,bool releasing,SourceSpan span) {
    if (releasing) {
        // Preflight the existing backing-release logic before a native call
        // that is admitted solely as non-dispatching. This is a speculative
        // check: the actual post-observation removal retains normal release
        // provenance, diagnostics and invalidation on the original state.
        State probe=state;
        Primitive release_effect;release_effect.kind=Primitive::Kind::Release;
        release_effect.family="abstract memory runtime::aligned_heap";release_effect.null_allowed=true;
        release(probe,release_effect,args,span);
        return;
    }
    const auto size=state.interval(args.at(0));
    if ((!size.low_known || size.low<=0) && !proven_integer_at_least(state,args.at(0).symbol,1))
        fail(span,"acquisition requires a proved nonzero byte count");
    if (!positive_power_of_two(state,args.at(1),K::kw_usize,program.target_layout.pointer_size))
        fail(span,"acquisition alignment must be proved a positive power of two");
}

std::vector<Outcome> Engine::invoke(const Function& fn, State state, const std::vector<Value>& args,
    Id caller_frame, SourceSpan call_span) {
    if (unsupported_crt_callback_configuration(fn)) fail(call_span,"native CRT allocator callback configuration requires a checked interference contract");
    ExecutionProfile::Invocation profiled(profile,fn.id,profile?identifiers.find(fn.name):std::string_view{},
        fn.external && !fn.abstract_contract);
    budget(call_span);
    // The first window-class model does not assert that any unrelated native
    // call preserves registrations or cannot dispatch the retained WndProc.
    // Only the exact checked UnregisterClassW transition and compiler-only
    // intrinsics are admitted until concrete native dispatch is modeled.
    if (!state.native_window_classes.empty() && fn.external && fn.function_abi!=core::intrinsic_binding) {
        auto name=identifiers.find(fn.name);
        if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
        // These exact native queries cannot dispatch window callbacks or
        // access caller storage. Check their concrete scalar ABI and lexical
        // self observation, not merely a similarly named foreign declaration.
        bool scalar_query=false;
        if ((name=="GetCurrentThreadId" || name=="GetLastError") && !fn.c_variadic && fn.parameters.empty() &&
            !fn.return_type.pointer_depth && !fn.return_type.reference_access && builtin(fn.return_type)==K::kw_u32) {
            usize observations=0,thread_identity_claims=0;
            bool safe=true;
            for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
                if (ins.kind==I::Kind::Call) {
                    if (ins.callee==fn.id) ++observations;
                    else {
                        const auto* helper=program.find(ins.callee);
                        if (name=="GetCurrentThreadId" && helper && helper->function_abi==core::intrinsic_binding &&
                            core::find_intrinsic(identifiers.find(helper->name))==core::Intrinsic::AbstractCurrentThreadId)
                            ++thread_identity_claims;
                        else safe=false;
                    }
                } else switch (ins.kind) {
                    case I::Kind::Parameter: case I::Kind::Integer: case I::Kind::Boolean: case I::Kind::ZeroInitialize:
                    case I::Kind::Conversion: case I::Kind::Allocate: case I::Kind::Load: case I::Kind::Store: break;
                    default: safe=false;break;
                }
            }
            scalar_query=safe && observations==1 && thread_identity_claims==(name=="GetCurrentThreadId"?1:0);
        }
        if (!exact_nonretaining_strlen(fn) && !exact_nonretaining_memset(fn) && !exact_nonretaining_utf8_conversion(fn) &&
            !exact_default_aligned_crt_effect(fn,false) && !exact_default_aligned_crt_effect(fn,true) &&
            (!fn.abstract_contract || fn.function_abi!="\"system\"" || !(name=="UnregisterClassW" || scalar_query) ||
             (!fn.native_symbol.empty() && fn.native_symbol!=name)))
            fail(call_span,"native operation while a window callback is retained requires a concrete callback interference contract");
    }
    if (fn.abstract_contract) {
        state.quantified_read_ok=false;
        if (!fn.external || primitives.contains(fn.id.index()) || fn.blocks.empty())
            fail(call_span,"abstract foreign contract has a conflicting or incomplete model");
        // Pure scalar guards and explicitly modeled resource-local memory
        // transitions do not access the library's named global storage.
        // Opaque object fields still require an exclusive state context.
        const bool opaque_model=std::any_of(fn.blocks.begin(),fn.blocks.end(),[](const auto& block) {
            return std::any_of(block.instructions.begin(),block.instructions.end(),[](const auto& instruction) {
                return instruction.kind==I::Kind::AbstractFieldRead || instruction.kind==I::Kind::AbstractFieldWrite;
            });
        });
        // An exclusively handed-off heap root can be consumed by a modeled
        // release, but this is not permission for arbitrary native child effects.
        const bool child_release = state.child_first_id && args.size()==1 &&
            args[0].address.kind==AddressKind::Region && !args[0].address.sum_member &&
            !args[0].address.offset_symbol && args[0].address.offset.exact() && args[0].address.offset.low==0 &&
            state.child_graph_roots.contains(args[0].address.region) && !opaque_model &&
            std::any_of(fn.blocks.begin(),fn.blocks.end(),[](const auto& block) {
                return std::any_of(block.instructions.begin(),block.instructions.end(),[](const auto& instruction) {
                    return instruction.kind==I::Kind::AbstractMemoryRemove;
                });
            }) && std::none_of(fn.blocks.begin(),fn.blocks.end(),[](const auto& block) {
                return std::any_of(block.instructions.begin(),block.instructions.end(),[](const auto& instruction) {
                    return instruction.kind==I::Kind::AbstractMemoryAdd;
                });
            });
        const auto contains_operation=[&](auto predicate) {
            return std::any_of(fn.blocks.begin(),fn.blocks.end(),[&](const auto& block) {
                return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                    if (ins.kind!=I::Kind::Call || !ins.callee) return false;
                    const auto* helper=program.find(ins.callee);
                    return helper && helper->function_abi==core::intrinsic_binding &&
                        predicate(core::find_intrinsic(identifiers.find(helper->name)));
                });
            });
        };
        const bool address_model=contains_operation(core::abstract_address_intrinsic) && !opaque_model;
        const bool thread_model=contains_operation(core::abstract_thread_intrinsic);
        // An explicitly observed native scalar-only contract, or one
        // synchronous typed output, has no unmodeled pointer/global effects
        // in its proof body. The API specification is trusted, but actual
        // output accesses still pass the ordinary thread permission gate.
        const auto pointers=std::count_if(fn.parameters.begin(),fn.parameters.end(),[](const auto& parameter) {
            return parameter.type.pointer_depth || parameter.type.reference_access;
        });
        const bool synchronous_model=!opaque_model && !fn.return_type.pointer_depth &&
            (pointers==0 || (pointers==1 && contains_operation([](auto op){return op==core::Intrinsic::AbstractObserveOutput;}))) &&
            std::all_of(fn.blocks.begin(),fn.blocks.end(),[&](const auto& block) {
                return std::all_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                    if (ins.kind==I::Kind::AbstractMemoryAdd || ins.kind==I::Kind::AbstractMemoryRemove) return false;
                    if (ins.kind!=I::Kind::Call || ins.callee==fn.id) return true;
                    const auto* helper=program.find(ins.callee);
                    if (!helper) return false;
                    if (helper->function_abi==core::intrinsic_binding) {
                        auto op=core::find_intrinsic(identifiers.find(helper->name));
                        return op==core::Intrinsic::AbstractCurrentThreadId || op==core::Intrinsic::AbstractObserveOutput ||
                            op==core::Intrinsic::AbstractObserveNonalertableSleep;
                    }
                    return closed_scalar_function(*helper);
                });
            });
        // An actual C abort does not return. Its explicit termination(false)
        // claim may discard the outstanding child effects only in a closed
        // process context with no possible previously installed Cinnabar
        // signal handler/observer. Do not waive exclusivity for an arbitrary
        // foreign function that merely has a termination-shaped proof body.
        const bool parent_abnormal_termination=[&] {
            auto name=identifiers.find(fn.name);
            if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
            if (state.child_first_id || !state.has_children() || opaque_model || !fn.external ||
                name!="abort" || fn.function_abi!="\"C\"" || fn.c_variadic || fn.dynamic_import ||
                (!fn.native_symbol.empty() && fn.native_symbol!=name) ||
                !fn.parameters.empty() || !args.empty() || fn.return_type.pointer_depth ||
                fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_void ||
                fn.blocks.empty() || !fn.lifetime_transitions.empty())
                return false;
            std::set<usize> seen;
            auto current=fn.blocks.front().id;
            bool observed=false,temporary_initialized=false;
            intermediate::Value::ID cleanup_false,temporary,loaded_false;
            SourceSpan false_span{};
            const auto bool_type=[&](Type type) {
                return !type.pointer_depth && !type.reference_access && builtin(type)==K::kw_bool;
            };
            const auto same_span=[](SourceSpan a,SourceSpan b) {
                return a.file==b.file && a.offset==b.offset && a.length==b.length;
            };
            while (current && current.index()<fn.blocks.size() && seen.insert(current.index()).second) {
                const auto& block=fn.blocks.at(current.index());
                for (usize index=0;index<block.instructions.size();++index) {
                    const auto& ins=block.instructions[index];
                    if (ins.kind==I::Kind::Boolean && !ins.boolean && ins.result && !cleanup_false &&
                        bool_type(ins.type) && ins.arguments.empty()) {
                        cleanup_false=ins.result;false_span=ins.span;
                        continue;
                    }
                    // Ordinary argument lowering materializes a Boolean
                    // rvalue for potential reference binding, even though
                    // this selected intrinsic takes it by value. Support
                    // exactly that single false-literal full-expression
                    // temporary; it has no external or surviving identity.
                    if (ins.kind==I::Kind::Allocate && cleanup_false && !temporary && !ins.boolean &&
                        ins.result && ins.arguments.empty() && bool_type(ins.operand_type) &&
                        ins.type.pointer_depth==1 && !ins.type.reference_access &&
                        ins.type.class_type==ins.operand_type.class_type && same_span(ins.span,false_span)) {
                        temporary=ins.result;
                        continue;
                    }
                    if (ins.kind==I::Kind::Store && temporary && !temporary_initialized && !ins.result &&
                        ins.arguments.size()==2 && ins.arguments[0]==temporary && ins.arguments[1]==cleanup_false &&
                        bool_type(ins.type) && same_span(ins.span,false_span)) {
                        temporary_initialized=true;
                        continue;
                    }
                    if (ins.kind==I::Kind::Load && temporary_initialized && !loaded_false && ins.result &&
                        ins.arguments.size()==1 && ins.arguments[0]==temporary && bool_type(ins.type) &&
                        same_span(ins.span,false_span)) {
                        loaded_false=ins.result;
                        continue;
                    }
                    if (ins.kind==I::Kind::Call && ins.callee==fn.id && !observed &&
                        ins.arguments.empty() && !ins.result && !ins.boolean && ins.type==fn.return_type) {
                        observed=true;
                        continue;
                    }
                    if (ins.kind==I::Kind::Call && observed && ins.boolean && !ins.result &&
                        cleanup_false && ins.arguments.size()==1 &&
                        (ins.arguments[0]==cleanup_false || (loaded_false && ins.arguments[0]==loaded_false))) {
                        const auto* operation=program.find(ins.callee);
                        if (!operation || operation->function_abi!=core::intrinsic_binding ||
                            core::find_intrinsic(identifiers.find(operation->name))!=core::Intrinsic::AbstractObserveTermination)
                            return false;
                        // The executor treats the checked termination claim
                        // as immediately terminal. A generated scope endpoint
                        // of the trivial argument is after that operation;
                        // no other lifetime action may be hidden in this body.
                        if (temporary) {
                            if (!temporary_initialized || fn.lifetime_ends.size()!=1) return false;
                            const auto& end=fn.lifetime_ends.front();
                            if (end.address!=temporary || end.block!=current || end.before_instruction<=index ||
                                end.before_instruction>block.instructions.size() || end.member_index ||
                                (end.kind!=Function::LifetimeEnd::Kind::Scope &&
                                 end.kind!=Function::LifetimeEnd::Kind::ConditionalScope))
                                return false;
                        } else if (!fn.lifetime_ends.empty()) return false;
                        // The C library abort contract may invoke the
                        // process signal handler before termination. The
                        // default closed source process has no installed
                        // Cinnabar handler or accessible unmodeled storage.
                        // A known spawned thread's opaque handle is not an
                        // accessible memory region merely because it was
                        // passed to WaitForSingleObject.
                        if (!native_abort_isolation_available || !state.running_program || state.infer_requirements || state.independent_library_globals ||
                            state.native_unknown_global_observer || state.native_abort_observer || !state.native_window_classes.empty() ||
                            !state.borrowed_native_regions.empty() ||
                            std::any_of(state.native_scalar_resources.begin(),state.native_scalar_resources.end(),
                                [](const auto& entry){return entry.second.live;}) ||
                            std::any_of(program.functions.begin(),program.functions.end(),[](const auto& entry) {
                                return !entry.external && entry.exported && (entry.native_extern || !entry.function_abi.empty());
                            }))
                            fail(call_span,"abnormal process termination with an outstanding child requires a closed source process with no possible native callback or signal-handler observer");
                        for (const auto& [slot,id]:state.global_slots) if (slot<program.named_storage.size()) {
                            const auto& named=program.named_storage[slot];
                            if (named.external || !named.native_symbol.empty() || !named.import_library.empty())
                                fail(call_span,"abnormal process termination cannot assume externally named storage is inaccessible to a native signal handler");
                        }
                        for (const auto& [id,region]:state.regions) if (region.alive!=Liveness::Dead) {
                            const auto bytes=state.extent(region);
                            const bool child_handle=region.kind==RegionKind::Resource && region.family=="native_handle" &&
                                region.read_only && !region.readable && bytes.exact() && bytes.low==0 &&
                                !region.parent && !region.backing && !region.placement_object && region.fields.empty() &&
                                region.cells.empty() && region.symbolic_cells.empty() &&
                                std::any_of(state.children.begin(),state.children.end(),[&](const auto& child) {
                                    return child->handle_region==id;
                                });
                            if (!child_handle && (region.native_global_publication_blocked ||
                                (region.native_exposed && !region.read_only) || region.native_opaque ||
                                region.native_module_lease || region.borrowed_value || region.terminated_string))
                                fail(call_span,"abnormal process termination requires no previously exposed mutable Cinnabar storage or retained native graph");
                        }
                        return true;
                    }
                    return false;
                }
                if (block.terminator.kind!=Term::Kind::Branch) return false;
                current=block.terminator.target;
            }
            return false;
        }();
        if ((!state.child_first_id && state.has_children() && !thread_model && !address_model && !synchronous_model &&
                !parent_abnormal_termination) ||
            (state.child_first_id && !child_release && !address_model && !synchronous_model) || (state.independent_library_globals && opaque_model))
            fail(call_span,"abstract foreign contract requires an exclusive calling context");
    }
    if (fn.external && !fn.abstract_contract) {
        // Compiler-bound atomic instructions are not foreign calls: the
        // primitive interpreter checks the exact ordering, storage, access
        // mode and any mutex permissions itself. They cannot expose a
        // pointer to unknown native code or re-enter a library.
        const auto intrinsic=fn.function_abi==core::intrinsic_binding?
            core::find_intrinsic(identifiers.find(fn.name)):core::Intrinsic::None;
        if ((intrinsic>=core::Intrinsic::AtomicLoad && intrinsic<=core::Intrinsic::AtomicFetchXor) ||
            intrinsic==core::Intrinsic::AtomicFence)
            return primitive_call(fn,std::move(state),args,caller_frame,call_span);
        // A legacy pure string read explicitly preserves its source. Other
        // native calls may invalidate borrowed library-owned storage.
        Id preserve_region=0;
        if (auto primitive=primitives.find(fn.id.index());primitive!=primitives.end() && primitive->second.kind==Primitive::Kind::ReadString &&
            args.at(primitive->second.address_parameter).address.kind==AddressKind::Region)
            preserve_region=args.at(primitive->second.address_parameter).address.region;
        expire_native_borrows(state,0,preserve_region,call_span);
        // A verified spawn transfers its graph to a checked child, not an
        // unknown external alias. Reject pre-existing exposure at acquisition.
        const auto modeled=primitives.find(fn.id.index());
        const auto verified_thread=program.imported_thread_contracts.find(fn.native_symbol);
        if ((modeled==primitives.end() || modeled->second.kind!=Primitive::Kind::Spawn) &&
            (verified_thread==program.imported_thread_contracts.end() || (!verified_thread->second.spawn && !verified_thread->second.abstract_wait)))
            expose_native_arguments(state,args);
        // An external call without a complete abstract-state model has no
        // preservation guarantee for opaque native objects.
        if (!program.imported_scalar_contracts.contains(fn.native_symbol))
            state.abstract_fields.clear();
        // Independent mutable state is a sequential Cinnabar transition.
        // An arbitrary native call can re-enter a library or arrange an
        // unseen writer; only a verified scalar-only CBI operation is closed.
        if (state.independent_library_globals && std::any_of(state.global_slots.begin(),state.global_slots.end(),[&](const auto& slot) {
                const auto& region=state.regions.at(slot.second);
                return region.kind==RegionKind::Global && !region.read_only && scalar(region.object_type);
            }) && !program.imported_scalar_contracts.contains(fn.native_symbol))
            fail(call_span,"independent mutable global transition requires a verified foreign interference contract");
        // This declaration is bound to the compiler-generated test reporter,
        // never to an imported/user-provided state transition.
        if (test_diagnostics.reporters.contains(fn.id.index()))
            return report_test_diagnostic(fn,std::move(state),args,call_span);
        if (auto contract=program.imported_thread_contracts.find(fn.native_symbol);contract!=program.imported_thread_contracts.end())
            return imported_thread_call(fn,contract->second,std::move(state),args,caller_frame,call_span);
        if (auto contract=program.imported_record_contracts.find(fn.native_symbol);contract!=program.imported_record_contracts.end())
            return imported_record_call(fn,contract->second,std::move(state),args,caller_frame,call_span);
        if (auto contract=program.imported_byte_contracts.find(fn.native_symbol);contract!=program.imported_byte_contracts.end())
            return imported_byte_call(fn,contract->second,std::move(state),args,caller_frame,call_span);
        if (auto contract=program.imported_scalar_contracts.find(fn.native_symbol);contract!=program.imported_scalar_contracts.end())
            return imported_scalar_call(fn,contract->second,std::move(state),args,call_span);
        for (const auto& parameter:fn.parameters)
            if (parameter.type.reference_access==3) fail(call_span,"foreign consuming reference needs a verified lifetime transfer contract");
        return primitive_call(fn,std::move(state),args,caller_frame,call_span);
    }
    if (fn.inline_imported) fail(call_span,"imported function needs a verified state contract in its CBI");
    if (fn.blocks.empty() || args.size() != fn.parameters.size()) fail(call_span,"function body or parameter contract is incomplete");
    ActiveInvocation invocation;
    invocation.function=fn.id;
    const bool may_recurse=recursive_functions.contains(fn.id.index());
    if (may_recurse) invocation.exact_arguments.resize(args.size());
    const auto pointer_size=program.target_layout.pointer_size;
    for (usize index=0;may_recurse && index<args.size();++index) {
        const auto type=fn.parameters[index].type;
        if (type.pointer_depth || type.reference_access || args[index].type!=type) continue;
        if (auto bits=exact_integer(args[index],state.interval(args[index]),builtin(type),pointer_size)) {
            IntegerBits packed{};
            for (unsigned word=0;word<bits->getNumWords();++word) packed[word]=bits->getRawData()[word];
            invocation.exact_arguments[index]=packed;
        }
    }
    if (auto ancestor=std::find_if(active_invocations.rbegin(),active_invocations.rend(),[&](const auto& entry){return entry.function==fn.id;});
        ancestor!=active_invocations.rend()) {
        if (!may_recurse || ancestor->exact_arguments.size()!=args.size())
            fail(call_span,"indirect recursive function requires a converged recursive state summary");
        // Bounded recursive unfolding is valid only with an exact mathematical
        // ranking value which moves strictly in one direction on this chain.
        // The actual body is still interpreted at every uncached call; reaching
        // the depth/path budget is a rejection, never an assumed base case.
        const auto direction=[&](usize index)->int {
            if (!invocation.exact_arguments[index] || !ancestor->exact_arguments[index]) return 0;
            const auto kind=builtin(fn.parameters[index].type);
            const auto width=integer_width(kind,pointer_size);
            const auto previous=llvm::APInt(width,llvm::ArrayRef<u64>(ancestor->exact_arguments[index]->data(),(width+63)/64));
            const auto next=llvm::APInt(width,llvm::ArrayRef<u64>(invocation.exact_arguments[index]->data(),(width+63)/64));
            if (previous==next) return 0;
            return (signed_integer_kind(kind)?previous.slt(next):previous.ult(next))?1:-1;
        };
        if (ancestor->ranking_parameter) {
            const auto index=*ancestor->ranking_parameter;
            if (direction(index)==ancestor->ranking_direction) {
                invocation.ranking_parameter=index;invocation.ranking_direction=ancestor->ranking_direction;
            }
        } else for (usize index=0;index<args.size();++index) if (const auto change=direction(index)) {
            invocation.ranking_parameter=index;invocation.ranking_direction=change;break;
        }
        if (!invocation.ranking_parameter)
            fail(call_span,"recursive function requires a converged recursive state summary or strictly progressing exact argument");
        if ((!executable_target || !state.running_program) && !closed_scalar_function(fn)) {
            // Exact recursion in a closed caller is checked against its real
            // storage. An independent inferred entry may instead contain
            // arbitrary symbolic pointee values or unresolved object state;
            // exhaustive recursive unfolding of those states is not a
            // reusable proof and can explode exponentially. Preserve the
            // boundary until a relational recursive summary is available.
            const bool symbolic=std::any_of(args.begin(),args.end(),[&](const Value& argument) {
                if (!argument.type.pointer_depth) {
                    const auto kind=builtin(argument.type);
                    return integer_width(kind,pointer_size) && !exact_integer(argument,state.interval(argument),kind,pointer_size);
                }
                if (argument.address.kind!=AddressKind::Region || argument.address.offset_symbol || !argument.address.offset.exact()) return true;
                const auto& region=state.regions.at(argument.address.region);
                if (region.kind==RegionKind::Parameter || region.kind==RegionKind::External || region.alive!=Liveness::Live) return true;
                if (const auto cell=region.cells.find(argument.address.offset.low);cell!=region.cells.end() && !cell->second.type.pointer_depth) {
                    const auto kind=builtin(cell->second.type);
                    if (integer_width(kind,pointer_size) && !exact_integer(cell->second.value,state.interval(cell->second.value),kind,pointer_size)) return true;
                }
                return false;
            });
            if (symbolic) fail(call_span,"effectful recursive function requires a converged recursive state summary for symbolic caller state");
        }
    }
    contextual_calls.insert(fn.id.index());
    const bool begins_recursive_budget=invocation.ranking_parameter.has_value() && !recursive_budget_start;
    if (begins_recursive_budget) recursive_budget_start=std::pair{steps,paths};
    call_stack.push_back(fn.id);
    active_invocations.push_back(std::move(invocation));
    struct Pop {
        std::vector<Function::ID>& stack;std::vector<ActiveInvocation>& active;
        std::optional<std::pair<usize,usize>>& budget;bool owns_budget;
        ~Pop(){active.pop_back();stack.pop_back();if (owns_budget) budget.reset();}
    } pop{call_stack,active_invocations,recursive_budget_start,begins_recursive_budget};
    Frame frame;
    frame.id = state.fresh();
    frame.arguments = args;
    if (fn.abstract_contract && fn.external) frame.abstract_native_arguments=args;
    frame.abstract_call_site = call_span;
    std::vector<std::pair<Id,Id>> consumed;
    // A consuming reference takes destruction responsibility for a complete
    // object in its caller's storage, not a second copy of the object.
    const auto reown=[](auto&& self,State& path,Id id,Id owner)->void {
        auto& region=path.regions.at(id);region.owner_frame=owner;
        for (const auto& [slot,child]:region.fields) self(self,path,child,owner);
    };
    for (usize index=0;index<args.size();++index) {
        if (fn.parameters[index].type.reference_access!=3) continue;
        const auto& address=args[index].address;
        if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
            !address.offset.exact() || address.offset.low!=0)
            fail(call_span,"consuming reference requires a complete object with transferred responsibility");
        auto& region=state.regions.at(address.region);
        auto pending=state.pending_relinquish.find(address.region);
        bool bearer=region.owner_frame==caller_frame;
        if (!bearer && region.placement_object && region.backing && !region.parent) {
            // A standalone placement object has no ordinary local
            // destruction bearer. Its backing retains the storage obligation;
            // the caller's checked indirect relinquishment transfers only
            // this object's lifetime to the consuming constructor.
            const auto& backing=state.regions.at(region.backing);
            const auto live=backing.object_regions.find(region.backing_offset);
            bearer=backing.alive==Liveness::Live && !backing.read_only &&
                live!=backing.object_regions.end() && live->second==address.region;
        }
        if (region.parent) {
            const auto& parent=state.regions.at(region.parent);
            bearer=parent.alive==Liveness::Live && parent.owner_frame==region.owner_frame && !region.read_only &&
                std::any_of(parent.fields.begin(),parent.fields.end(),[&](const auto& slot){return slot.second==address.region;});
        }
        if (!caller_frame || pending==state.pending_relinquish.end() || pending->second!=caller_frame ||
            !bearer || region.kind!=RegionKind::Stack || region.alive!=Liveness::Live)
            fail(call_span,"consuming reference requires an explicit transfer from its current responsibility bearer");
        state.pending_relinquish.erase(pending);
        consumed.emplace_back(address.region,region.owner_frame);
        reown(reown,state,address.region,frame.id);
    }
    check_call_inputs(fn,state,args,call_span);
    const auto frame_id = frame.id;
    guard_native_stack(call_span);
    auto outcomes = execute(fn,std::move(state),std::move(frame),fn.blocks.front().id,0);
    if (fn.abstract_contract && outcomes.empty())
        fail(call_span,"abstract contract has no modeled native outcome");
    for (auto& outcome : outcomes) {
        auto base=SuspendedStateStorage::shared_baseline(outcome.path);
        check_call_result(fn,outcome,frame_id);
        leave_frame(outcome.state(),frame_id,caller_frame,outcome.result,
            outcome.exit_span.file?outcome.exit_span:fn.span,outcome.terminated);
        // The lifetime has ended, but the physical stack storage will still
        // leave its original caller's scope. Keep its dead provenance there.
        for (const auto& [id,owner]:consumed) {
            if (!outcome.terminated && outcome.state().regions.at(id).alive!=Liveness::Dead)
                fail(call_span,"consuming call did not end its transferred object lifetime");
            reown(reown,outcome.state(),id,owner);
        }
        SuspendedStateStorage::repack(outcome.path,std::move(base));
    }
    return outcomes;
}

// A closed value-only call graph cannot observe caller memory or transfer
// ownership. Check the entire reachable graph, including recursive SCCs,
// before caching any member as closed. A provisional visit is not a proof.
bool Engine::closed_scalar_function(const Function& fn) {
    if (auto found=closed_scalar_functions.find(fn.id.index());found!=closed_scalar_functions.end()) return found->second;
    const auto integer=[&](Type type) {
        return !type.pointer_depth && !type.reference_access && integer_width(builtin(type),program.target_layout.pointer_size);
    };
    std::set<usize> visited;
    std::vector<const Function*> pending{&fn};
    const auto reject=[&]{closed_scalar_functions.emplace(fn.id.index(),false);return false;};
    while (!pending.empty()) {
        const auto& current=*pending.back();pending.pop_back();
        if (!visited.insert(current.id.index()).second) continue;
        if (auto found=closed_scalar_functions.find(current.id.index());found!=closed_scalar_functions.end()) {
            if (!found->second) return reject();
            continue;
        }
        if (current.external || current.inline_imported || current.native_extern || current.c_variadic || current.meta_inline ||
            !current.function_abi.empty() || current.program_lifetime_helper || current.id==test_entry ||
            primitives.contains(current.id.index()) || current.blocks.empty() || !current.lifetime_transitions.empty() ||
            !integer(current.return_type) || current.parameters.size()>16) return reject();
        for (const auto& parameter:current.parameters) if (!integer(parameter.type)) return reject();
        std::set<usize> locals;
        for (const auto& block:current.blocks) for (const auto& ins:block.instructions) if (ins.kind==I::Kind::Allocate) {
            if (ins.boolean || !ins.result || !integer(ins.operand_type) || ins.type.pointer_depth!=1) return reject();
            locals.insert(ins.result.index());
        }
        for (const auto& event:current.lifetime_ends) if (event.relocation_destination || !event.address || !locals.contains(event.address.index()) ||
            (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return reject();
        for (const auto& block:current.blocks) {
            if (block.terminator.kind==Term::Kind::Terminate) return reject();
            for (const auto& ins:block.instructions) switch (ins.kind) {
            case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::Parameter:case I::Kind::ZeroInitialize:
            case I::Kind::SizeOf:case I::Kind::AlignOf:
                if (!integer(ins.type)) return reject();
                break;
            case I::Kind::Load:case I::Kind::Store:
                if (!integer(ins.type) || ins.arguments.empty() || !locals.contains(ins.arguments.front().index())) return reject();
                break;
            case I::Kind::Conversion:case I::Kind::Binary:
                if (!integer(ins.type) || !integer(ins.operand_type)) return reject();
                break;
            case I::Kind::Allocate:break;
            case I::Kind::Call: {
                const auto* callee=program.find(ins.callee);
                if (!callee || !integer(ins.type)) return reject();
                pending.push_back(callee);break;
            }
            default:return reject();
            }
        }
    }
    // Every reachable function's own reachable subset is now proved closed.
    for (auto id:visited) closed_scalar_functions.emplace(id,true);
    return true;
}

// Compute an overapproximation of every parameter that can influence a
// checked value-only transition. The local memory graph is a may-dependence
// graph: a load depends on every stored value at that exact allocation site,
// regardless of branch or iteration. Every branch, return, arithmetic,
// conversion and call operand is an obligation sink even if its result is
// discarded. Graph reachability, not execution or path unrolling, proves
// that an unmarked parameter cannot change any of these observations.
static u32 scalar_argument_relevance(const Function& fn,const Program& program,
    const auto& plain_integer,bool recursive) {
    const auto all=fn.parameters.size()<=16?
        ((u32{1}<<fn.parameters.size())-1):std::numeric_limits<u32>::max();
    if (program.find(fn.id)!=&fn || recursive || fn.abstract_contract ||
        fn.parameters.size()>16 || fn.blocks.size()>128 ||
        !plain_integer(fn.return_type)) return all;
    for (const auto& parameter:fn.parameters) if (!plain_integer(parameter.type)) return all;
    std::map<usize,Type> definitions,slots;
    usize instructions=0;
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
        if (++instructions>512) return all;
        if (ins.result && !definitions.emplace(ins.result.index(),ins.type).second) return all;
        if (ins.kind==I::Kind::Allocate) {
            if (!ins.result || ins.boolean || !plain_integer(ins.operand_type) ||
                ins.type.pointer_depth!=1 || ins.type.reference_access || !ins.arguments.empty())
                return all;
            slots.emplace(ins.result.index(),ins.operand_type);
        } else if (ins.result && !plain_integer(ins.type)) return all;
    }
    const auto value=[&](intermediate::Value::ID id)->bool {
        const auto at=id?definitions.find(id.index()):definitions.end();
        return at!=definitions.end() && plain_integer(at->second);
    };
    std::map<usize,std::vector<usize>> dependencies;
    std::map<usize,usize> parameters;
    std::vector<usize> pending;
    const auto sink=[&](intermediate::Value::ID id) {
        if (!value(id)) return false;
        pending.push_back(id.index());return true;
    };
    for (const auto& block:fn.blocks) {
        const auto& term=block.terminator;
        switch (term.kind) {
        case Term::Kind::Return:if (!sink(term.value)) return all;break;
        case Term::Kind::ConditionalBranch:if (!sink(term.condition)) return all;break;
        case Term::Kind::Branch:break;
        default:return all;
        }
        for (const auto& ins:block.instructions) {
            switch (ins.kind) {
            case I::Kind::Parameter:
                if (!ins.result || !ins.arguments.empty() || ins.parameter_index>=fn.parameters.size() ||
                    ins.type!=fn.parameters[ins.parameter_index].type) return all;
                parameters.emplace(ins.result.index(),ins.parameter_index);break;
            case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
            case I::Kind::SizeOf:case I::Kind::AlignOf:case I::Kind::Allocate:
                if (!ins.result || !ins.arguments.empty()) return all;
                break;
            case I::Kind::Load:case I::Kind::Store: {
                const bool write=ins.kind==I::Kind::Store;
                if (ins.arguments.size()!=(write?2:1) || !ins.arguments.front()) return all;
                const auto at=slots.find(ins.arguments.front().index());
                if (at==slots.end() || !same_object_type(at->second,ins.type)) return all;
                if (write) {
                    const auto stored=ins.arguments[1];
                    if (!value(stored) || !same_object_type(definitions.at(stored.index()),ins.type)) return all;
                    dependencies[at->first].push_back(stored.index());
                } else {
                    if (!ins.result) return all;
                    dependencies[ins.result.index()].push_back(at->first);
                }
                break;
            }
            case I::Kind::Binary:case I::Kind::Conversion:case I::Kind::Call:
                if (!plain_integer(ins.type)) return all;
                if (ins.kind==I::Kind::Call) {
                    const auto* callee=program.find(ins.callee);
                    if (!callee || !plain_integer(callee->return_type) ||
                        std::any_of(callee->parameters.begin(),callee->parameters.end(),[&](const auto& p){return !plain_integer(p.type);}))
                        return all;
                } else if (!plain_integer(ins.operand_type)) return all;
                // The operands themselves are observable obligations. In
                // particular, a discarded divide, shift, conversion or
                // nested call must not disappear from the relevance key.
                for (auto arg:ins.arguments) {
                    if (!sink(arg)) return all;
                    if (ins.result) dependencies[ins.result.index()].push_back(arg.index());
                }
                break;
            default:return all;
            }
        }
    }
    // Closed scalar validation already establishes that these slots hold
    // no escaping memory or pointer values. A local load/store can fail
    // for a lifetime/initialization reason, but that depends on the
    // checked control path and allocation site, not the integer spelling
    // placed in the slot. Every control path predicate is a sink above.
    u32 relevant=0;
    std::set<usize> visited;
    while (!pending.empty()) {
        const auto id=pending.back();pending.pop_back();
        if (!visited.insert(id).second) continue;
        if (const auto at=parameters.find(id);at!=parameters.end())
            relevant|=u32{1}<<at->second;
        if (const auto at=dependencies.find(id);at!=dependencies.end())
            pending.insert(pending.end(),at->second.begin(),at->second.end());
    }
    return relevant;
}

// Lowering may allocate the target of an acyclic edge before its source
// (notably switch labels and dispatch tests). Numeric block order is not a
// ranking proof. Check the actual finite graph, retaining the old cases and
// rejecting cycles, malformed IDs and loops without skipping body checks.
static bool acyclic_scalar_cfg(const Function& fn) {
    const auto count=fn.blocks.size();
    if (!count) return false;
    std::vector<usize> incoming(count);
    const auto edges=[&](usize index,auto&& visit) {
        const auto& term=fn.blocks[index].terminator;
        if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) visit(term.target);
        if (term.kind==Term::Kind::ConditionalBranch) visit(term.alternate_target);
    };
    bool valid=true;
    for (usize index=0;index<count;++index) {
        if (!fn.blocks[index].id || fn.blocks[index].id.index()!=index) return false;
        edges(index,[&](auto target) {
            if (!target || target.index()>=count) valid=false;
            else ++incoming[target.index()];
        });
    }
    if (!valid) return false;
    std::vector<usize> ready;ready.reserve(count);
    for (usize index=0;index<count;++index) if (!incoming[index]) ready.push_back(index);
    for (usize index=0;index<ready.size();++index) edges(ready[index],[&](auto target) {
        if (!--incoming[target.index()]) ready.push_back(target.index());
    });
    return ready.size()==count;
}

std::optional<std::vector<Outcome>> Engine::reuse_scalar_summary(const Function& fn,State& state,
    const std::vector<Value>& args,SourceSpan span) {
    // A replayed/synthetic Function can have a producer's numeric ID but
    // different IR. It must not read or populate that source's exact keys.
    if (program.find(fn.id)!=&fn || args.size()!=fn.parameters.size() || !closed_scalar_function(fn)) return {};
    for (usize index=0;index<args.size();++index) if (args[index].type!=fn.parameters[index].type) return {};
    auto& summary=local_scalar_summaries[fn.id.index()];
    const auto pointer_size=program.target_layout.pointer_size;
    const auto bits_value=[&](Type type,const IntegerBits& bits) {
        Value value;value.type=type;value.range=numeric_type_range(type);
        const auto kind=builtin(type);
        const auto width=integer_width(kind,pointer_size);
        const llvm::APInt repr(width,llvm::ArrayRef<u64>(bits.data(),(width+63)/64));
        set_exact_integer(value,repr,signed_integer_kind(kind));
        return value;
    };
    const auto pack=[](const llvm::APInt& bits) {
        IntegerBits result{};
        for (unsigned index=0;index<bits.getNumWords();++index) result[index]=bits.getRawData()[index];
        return result;
    };
    // Only the original immutable Program function can share relevance
    // metadata. A synthetic replay using the same numeric function ID must
    // never inherit a source graph projection.
    const u32 all=(u32{1}<<args.size())-1;
    const auto plain_integer=[&](Type type) {
        if (type.pointer_depth || type.reference_access || !integer_width(builtin(type),pointer_size)) return false;
        const auto* cls=program.find(type.class_type);
        return cls && !cls->scoped_enum && !cls->unscoped_enum;
    };
    if (!summary.argument_relevance)
        summary.argument_relevance=scalar_argument_relevance(fn,program,plain_integer,recursive_functions.contains(fn.id.index()));
    const auto relevant=summary.argument_relevance.value_or(all);
    std::vector<IntegerBits> key;
    bool exact=true,projected_exact=true;
    for (usize index=0;index<args.size();++index) {
        const auto& argument=args[index];
        const auto bits=exact_integer(argument,state.interval(argument),builtin(argument.type),pointer_size);
        exact &= bits.has_value();
        if (!(relevant&(u32{1}<<index))) {
            // Typed zero is an isolated representative only. It is not a
            // claim about the caller's value or correlations; the source
            // dependency graph proved that spelling cannot affect any
            // checked observation.
            key.emplace_back(IntegerBits{});
        } else if (bits) key.push_back(pack(*bits));
        else {projected_exact=false;key.emplace_back(IntegerBits{});}
    }
    // Abandon an imprecise speculative summary, never a proof obligation.
    // The existing contextual evaluator remains the fallback for every
    // function or argument state outside the verified fragment.
    const bool active=std::find(call_stack.begin(),call_stack.end(),fn.id)!=call_stack.end();
    const bool numbered_forward=std::all_of(fn.blocks.begin(),fn.blocks.end(),[](const auto& block) {
        const auto& term=block.terminator;
        return ((term.kind!=Term::Kind::Branch && term.kind!=Term::Kind::ConditionalBranch) ||
            (term.target && term.target.index()>block.id.index())) &&
            (term.kind!=Term::Kind::ConditionalBranch || (term.alternate_target && term.alternate_target.index()>block.id.index()));
    });
    const auto isolated=[&](State input,const std::vector<Value>& values,bool probe)->std::optional<std::vector<Outcome>> {
        const auto old_steps=steps,old_paths=paths;
        const auto old_points=record_points;
        record_points=false;
        ++scalar_summary_body_evaluations;
        if (probe) {steps=0;paths=0;++scalar_partition_probe_depth;}
        struct EndProbe { usize& depth;bool active;~EndProbe(){if (active) --depth;} } end_probe{scalar_partition_probe_depth,probe};
        try {
            guard_native_stack(span);
            auto results=invoke(fn,std::move(input),values,0,span);
            record_points=old_points;
            if (probe) {steps=old_steps;paths=old_paths;}
            return results;
        } catch (const Failure&) {
            record_points=old_points;steps=old_steps;paths=old_paths;
            if (stop.stop_requested() || (active && !probe)) throw;
            return {};
        }
    };
    // A total, disjoint partition with exact results (or original-argument
    // identity) is a reusable relation for every incoming value. Candidate
    // probes are bounded by the existing verifier and only attempted once.
    if (!active && !summary.partition_attempted && (!exact || summary.exact.size()>=2)) {
        summary.partition_attempted=true;
        usize instructions=0;
        bool small=scalar_contract_domain(builtin(fn.return_type)).has_value();
        for (const auto& parameter:fn.parameters) small &= scalar_contract_domain(builtin(parameter.type)).has_value();
        for (const auto& block:fn.blocks) instructions+=block.instructions.size();
        const bool acyclic=acyclic_scalar_cfg(fn);
        if (small && acyclic && instructions<=128) {
            State symbolic;symbolic.infer_requirements=false;
            std::vector<Value> values;
            for (usize i=0;i<fn.parameters.size();++i) values.push_back(symbolic_parameter(symbolic,fn.parameters[i],i));
            if (auto results=isolated(std::move(symbolic),values,true)) if (auto contract=project_scalar_contract(fn,values,*results)) {
                bool precise=true;
                for (usize i=0;i<contract->cases.size();++i) {
                    const auto& a=contract->cases[i];
                    if (!a.result_argument && a.result.low!=a.result.high) precise=false;
                    for (usize j=0;j<i;++j) {
                        const auto& b=contract->cases[j];
                        bool overlaps=true;
                        for (usize k=0;k<a.arguments.size();++k) if (a.arguments[k].high<b.arguments[k].low || b.arguments[k].high<a.arguments[k].low) {overlaps=false;break;}
                        if (overlaps) precise=false;
                    }
                }
                if (precise) summary.partition=std::move(*contract);
            }
        }
        if (const auto* setting=std::getenv("CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE")) {
            const auto name=identifiers.find(fn.name);
            if (std::string_view(setting)=="1" || name.find(setting)!=std::string_view::npos)
                std::fprintf(stderr,"PROOF_SCALAR_PARTITION function=%.*s forward_numbering=%d acyclic=%d instructions=%zu cases=%zu\n",
                    static_cast<int>(name.size()),name.data(),numbered_forward,acyclic,instructions,
                    summary.partition?summary.partition->cases.size():0);
        }
    }
    const auto summarized_result=[&](State& path,const ScalarCase& branch) {
        if (branch.result_argument) return args[*branch.result_argument];
        const auto kind=builtin(fn.return_type);
        const auto bits=llvm::APInt(integer_width(kind,pointer_size),static_cast<u64>(branch.result.low),signed_integer_kind(kind));
        return path.remember(bits_value(fn.return_type,pack(bits)));
    };
    if (summary.partition && summary.partition->cases.size()==1) {
        // Total coverage of a single box is the entire input domain. No
        // caller constraints change and no full-state copy is needed.
        budget(span);++scalar_summary_partition_hits;contextual_calls.insert(fn.id.index());
        auto result=summarized_result(state,summary.partition->cases.front());
        return single_outcome({std::move(state),std::move(result),false,span});
    }
    if (summary.partition && exact) {
        for (const auto& branch:summary.partition->cases) {
            bool possible=true;
            for (usize index=0;index<args.size();++index) {
                const auto known=state.interval(args[index]);
                const auto constraint=branch.arguments[index];
                if (!known.exact() || known.low<constraint.low || known.low>constraint.high) {possible=false;break;}
            }
            if (!possible) continue;
            budget(span);++scalar_summary_partition_hits;contextual_calls.insert(fn.id.index());
            auto result=summarized_result(state,branch);
            return single_outcome({std::move(state),std::move(result),false,span});
        }
    }
    if (summary.partition && !exact) {
        const auto* category=program.find(fn.return_type.class_type);
        // During actual bounded progress replay, only a new immutable input
        // evaluated by that iteration may acquire a categorical relation.
        // The widened rank and all incoming correlations are outside this scope.
        const bool fresh_progress=progress_probe_depth==1 && progress_scalar_floor && independent_object_inference_probe_depth==1 && args.size()==1 &&
            args[0].symbol>=progress_scalar_floor && state.symbols.contains(args[0].symbol);
        const bool union_context=!std::getenv("CRUCIBLE_DISABLE_SCALAR_DISJUNCTION") && state.running_program &&
            !state.infer_requirements && !state.independent_library_globals &&
            !state.has_children() && !state.child_first_id && ((!progress_probe_depth && !independent_object_inference_probe_depth) || fresh_progress) &&
            !scalar_partition_probe_depth && !receiver_trace && !retry_trace && !optional_source_inference;
        if (progress_probe_depth && std::getenv("CRUCIBLE_PROGRESS_SCALAR_TRACE")) {
            const auto name=identifiers.find(fn.name);
            std::fprintf(stderr,"PROOF_PROGRESS_SCALAR_GATE function=%.*s fresh=%d context=%d floor=%llu symbol=%llu known_symbol=%d running=%d infer=%d independent=%zu partition=%zu child=%d retry=%d receiver=%d optional=%d\n",
                static_cast<int>(name.size()),name.data(),fresh_progress,union_context,static_cast<unsigned long long>(progress_scalar_floor),
                static_cast<unsigned long long>(args.empty()?Id{}:args[0].symbol),!args.empty() && state.symbols.contains(args[0].symbol),
                state.running_program,state.infer_requirements,independent_object_inference_probe_depth,scalar_partition_probe_depth,
                state.has_children() || state.child_first_id,retry_trace!=nullptr,receiver_trace!=nullptr,optional_source_inference);
        }
        if (union_context && category && (category->scoped_enum || category->unscoped_enum) &&
            args.size()==1 && args[0].symbol && !args[0].condition && plain_integer(args[0].type) &&
            builtin(args[0].type)!=K::kw_bool && !wide_integer(builtin(args[0].type),pointer_size) &&
            state.intervals.contains(args[0].symbol)) {
            struct Group { const ScalarCase* result;std::vector<Interval> allowed; };
            std::vector<Group> groups;std::map<i64,usize> group_for;
            bool precise=true;
            for (const auto& branch:summary.partition->cases) {
                if (branch.result_argument || branch.result.low!=branch.result.high || branch.arguments.size()!=1) {precise=false;break;}
                const auto known=state.interval(args[0]);const auto constraint=branch.arguments.front();
                const Interval intersection{known.low_known?std::max(known.low,constraint.low):constraint.low,
                    known.high_known?std::min(known.high,constraint.high):constraint.high};
                if (intersection.low>intersection.high) continue;
                auto [at,inserted]=group_for.emplace(branch.result.low,groups.size());
                if (inserted) groups.push_back({&branch,{}});
                groups[at->second].allowed.push_back(intersection);
            }
            if (precise && !groups.empty() && groups.size()>1 && !std::getenv("CRUCIBLE_DISABLE_SCALAR_RELATION")) {
                // A total checked pure unary relation need not eagerly choose
                // its categorical result. Keep the exact case relation on a
                // fresh result symbol; comparisons refine both immutable
                // endpoints. Unobserved result categories never fork memory.
                std::vector<State::UnaryScalarCase> cases;
                i64 low=groups.front().result->result.low,high=low;
                for (const auto& group:groups) {
                    const auto category=group.result->result.low;
                    low=std::min(low,category);high=std::max(high,category);
                    for (const auto& input:group.allowed) cases.push_back({input,category});
                }
                auto path=state;
                Value result;result.type=fn.return_type;result.range={low,high};
                result=path.remember(std::move(result));
                if (path.install_scalar_relation(args[0].symbol,result.symbol,std::move(cases))) {
                    if (const auto* setting=std::getenv("CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE")) {
                        const auto name=identifiers.find(fn.name);
                        if (std::string_view(setting)=="1" || name.find(setting)!=std::string_view::npos)
                            std::fprintf(stderr,"PROOF_SCALAR_RELATION function=%.*s partition_cases=%zu symbolic_results=1 progress=%d\n",
                                static_cast<int>(name.size()),name.data(),summary.partition->cases.size(),static_cast<int>(fresh_progress));
                    }
                    budget(span);++scalar_summary_partition_hits;contextual_calls.insert(fn.id.index());
                    return single_outcome({std::move(path),std::move(result),false,span});
                }
            }
            if (precise && !groups.empty()) {
                std::vector<Outcome> outcomes;
                SuspendedStateStorage suspended(identifiers.find(fn.name));
                // Because this verified closed relation has exactly one input
                // and one constant result per case, equal-result groups are
                // the exact union of input subsets, not the hull of them. No
                // path-local memory, external effects or multi-input relation
                // is joined. All caller facts remain present.
                for (auto& group:groups) {
                    auto path=state;
                    if (!path.refine_disjunction(args[0].symbol,std::move(group.allowed))) continue;
                    auto result=summarized_result(path,*group.result);
                    outcomes.push_back({std::move(path),std::move(result),false,span});
                    suspended.pack(outcomes.back().path,outcomes.size()-1);
                }
                if (!outcomes.empty()) {
                    if (const auto* setting=std::getenv("CRUCIBLE_PROOF_SCALAR_PARTITION_TRACE")) {
                        const auto name=identifiers.find(fn.name);
                        if (std::string_view(setting)=="1" || name.find(setting)!=std::string_view::npos)
                            std::fprintf(stderr,"PROOF_SCALAR_DISJUNCTION function=%.*s partition_cases=%zu exact_groups=%zu\n",
                                static_cast<int>(name.size()),name.data(),summary.partition->cases.size(),outcomes.size());
                    }
                    budget(span);++scalar_summary_partition_hits;contextual_calls.insert(fn.id.index());
                    return outcomes;
                }
            }
        }
        std::vector<Outcome> outcomes;
        SuspendedStateStorage suspended(identifiers.find(fn.name));
        for (const auto& branch:summary.partition->cases) {
            // Avoid copying the state for an impossible box. Repeated input
            // symbols are intersected consistently in the actual path.
            bool possible=true;
            for (usize index=0;index<args.size();++index) {
                const auto known=state.interval(args[index]);
                const auto constraint=branch.arguments[index];
                if ((known.low_known && known.low>constraint.high) || (known.high_known && known.high<constraint.low)) {possible=false;break;}
                if (!args[index].symbol && !known.exact()) {possible=false;break;}
            }
            if (!possible) continue;
            auto path=state;
            for (usize index=0;index<args.size();++index) {
                const auto known=path.interval(args[index]);const auto constraint=branch.arguments[index];
                const Interval intersection{known.low_known?std::max(known.low,constraint.low):constraint.low,
                    known.high_known?std::min(known.high,constraint.high):constraint.high};
                if (intersection.low>intersection.high) {possible=false;break;}
                if (builtin(args[index].type)==K::kw_bool && intersection.exact() && !known.exact() &&
                    !assume(path,args[index],intersection.low!=0,span)) {possible=false;break;}
                if (args[index].symbol && !path.narrow_interval(args[index].symbol,intersection)) {possible=false;break;}
            }
            if (!possible) continue;
            auto result=summarized_result(path,branch);
            outcomes.push_back({std::move(path),std::move(result),false,span});
            // Newly admitted graphs keep the exact disjunctive input cases.
            // Their suspended states can share immutable table entries without
            // joining the distinctions between input intervals.
            if (!numbered_forward) suspended.pack(outcomes.back().path,outcomes.size()-1);
        }
        if (!outcomes.empty()) {
            // A closed scalar classifier can map several disjoint input
            // boxes to the same exact enum alternative. Join those paths at
            // the call boundary instead of re-running the caller's effects
            // once for every spelling of a categorical outcome. Keep the
            // exact partition cached; only this invocation's input facts
            // are conservatively widened, never a caller memory region.
            const auto* result_class=program.find(fn.return_type.class_type);
            if (numbered_forward && result_class && (result_class->scoped_enum || result_class->unscoped_enum) && outcomes.size()>1) {
                std::map<i64,std::vector<usize>> groups;
                for (usize index=0;index<outcomes.size();++index) {
                    const auto& outcome=outcomes[index];
                    const auto result=outcome.state().interval(outcome.result);
                    if (!result.exact() || std::any_of(args.begin(),args.end(),[&](const Value& value){return value.symbol && value.symbol==outcome.result.symbol;})) continue;
                    groups[result.low].push_back(index);
                }
                std::map<usize,std::vector<usize>> joined_at;
                std::set<usize> merged;
                for (const auto& [category,members]:groups) if (members.size()>1) {
                    joined_at.emplace(members.front(),members);
                    merged.insert(members.begin()+1,members.end());
                }
                if (!joined_at.empty()) {
                    std::vector<Outcome> compact;
                    for (usize index=0;index<outcomes.size();++index) {
                        if (merged.contains(index)) continue;
                        const auto found=joined_at.find(index);
                        if (found==joined_at.end()) {compact.push_back(std::move(outcomes[index]));continue;}
                        auto path=state; // retains every incoming relation and lifetime
                        for (const auto& argument:args) if (argument.symbol) {
                            Interval hull=outcomes[index].state().interval(argument);
                            for (auto member:found->second) {
                                const auto part=outcomes[member].state().interval(argument);
                                hull.low_known &= part.low_known; hull.high_known &= part.high_known;
                                if (hull.low_known) hull.low=std::min(hull.low,part.low);
                                if (hull.high_known) hull.high=std::max(hull.high,part.high);
                            }
                            // Repeated argument identities remain consistent.
                            const auto incoming=path.interval(argument);
                            if (incoming.low_known && (!hull.low_known || incoming.low>hull.low)) {hull.low=incoming.low;hull.low_known=true;}
                            if (incoming.high_known && (!hull.high_known || incoming.high<hull.high)) {hull.high=incoming.high;hull.high_known=true;}
                            path.set_interval(argument.symbol,hull);
                        }
                        auto category=path.remember(outcomes[index].result);
                        compact.push_back({std::move(path),std::move(category),false,span});
                    }
                    outcomes=std::move(compact);
                }
            }
            budget(span);++scalar_summary_partition_hits;contextual_calls.insert(fn.id.index());
            return outcomes;
        }
    }
    if (!projected_exact) return {};
    if (auto found=summary.exact.find(key);found!=summary.exact.end()) {
        budget(span);++scalar_summary_exact_hits;contextual_calls.insert(fn.id.index());
        auto value=state.remember(bits_value(fn.return_type,found->second));
        return single_outcome({std::move(state),std::move(value),false,span});
    }
    // Execute a new exact input in a compact isolated proof state. No caller
    // region is reachable and only the checked numeric result is exported.
    // Consequently no dead callee locals or temporary symbols accumulate in
    // the caller, even for unique argument combinations.
    State detached;detached.infer_requirements=false;
    std::vector<Value> detached_arguments;
    for (usize i=0;i<key.size();++i) detached_arguments.push_back(detached.remember(bits_value(fn.parameters[i].type,key[i])));
    auto results=isolated(std::move(detached),detached_arguments,false);
    if (!results || results->size()!=1 || results->front().terminated || !results->front().state().requirements.empty()) return {};
    const auto& result=results->front();
    const auto bits=exact_integer(result.result,result.state().interval(result.result),builtin(fn.return_type),pointer_size);
    if (!bits || result.result.type!=fn.return_type) return {};
    const auto packed=pack(*bits);
    if (summary.exact.size()<256 && scalar_summary_entries<4096) {
        summary.exact.emplace(std::move(key),packed);++scalar_summary_entries;
    }
    auto value=state.remember(bits_value(fn.return_type,packed));
    return single_outcome({std::move(state),std::move(value),false,span});
}

// Restricted single native opaque-handle wait model. The checked body,
// including native observation and guarded effect, must remain available
// from the producer's exact source-backed CBI. Never recognize an API
// by its spelling alone or infer its effects from a C function type.
bool Engine::native_wait_forwarding_target(const Function& fn) const {
    if (!fn.external || !fn.abstract_contract || fn.inline_imported || fn.c_variadic ||
        (fn.function_abi!="\"C\"" && fn.function_abi!="\"system\"") ||
        fn.parameters.size()!=2 || fn.blocks.empty() || fn.blocks.size()>16 ||
        !fn.template_arguments.empty() || !fn.owner_arguments.empty() || !fn.lifetime_transitions.empty()) return false;
    const auto handle=fn.parameters[0].type, timeout=fn.parameters[1].type, result=fn.return_type;
    auto pointee=handle;pointee.remove_pointers();pointee.reference_access=0;
    if (handle.pointer_depth!=1 || handle.reference_access || builtin(pointee)!=K::kw_void ||
        !handle.mutable_pointee() || timeout.pointer_depth || timeout.reference_access || builtin(timeout)!=K::kw_u32 ||
        result.pointer_depth || result.reference_access || builtin(result)!=K::kw_u32) return false;
    usize observations=0,requirements=0,waits=0,instructions=0;
    std::set<usize> slots;
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
        if (++instructions>128) return false;
        switch (ins.kind) {
        case I::Kind::Parameter: case I::Kind::Integer: case I::Kind::Boolean:
        case I::Kind::NullPointer: case I::Kind::ZeroInitialize:
        case I::Kind::Binary: case I::Kind::Conversion:
            break;
        case I::Kind::Allocate:
            if (ins.boolean || !ins.result || !scalar(ins.operand_type)) return false;
            slots.insert(ins.result.index());break;
        case I::Kind::Load: case I::Kind::Store:
            if (ins.arguments.empty() || !ins.arguments.front() || !slots.contains(ins.arguments.front().index())) return false;
            break;
        case I::Kind::Call: {
            if (!ins.callee) return false;
            if (ins.callee==fn.id) {++observations;break;}
            const auto* called=program.find(ins.callee);
            if (!called || called->function_abi!=core::intrinsic_binding) return false;
            const auto op=core::find_intrinsic(identifiers.find(called->name));
            if (op==core::Intrinsic::AbstractRequireHandleUse) ++requirements;
            else if (op==core::Intrinsic::AbstractWaitHandle) ++waits;
            else return false;
            break;
        }
        default: return false;
        }
    }
    for (const auto& event:fn.lifetime_ends) if (event.relocation_destination || !event.address || !slots.contains(event.address.index()) ||
        event.member_index || (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return false;
    return observations==1 && requirements==1 && waits==1;
}

const Engine::LinearSummary* Engine::linear_summary(const Function& fn,bool native_callback,bool wait_forwarding) {
    auto& summaries=wait_forwarding?native_wait_forwarding_summaries:(native_callback?callback_summaries:linear_summaries);
    if (auto found=summaries.find(fn.id.index());found!=summaries.end())
        return found->second?&*found->second:nullptr;
    auto [slot,inserted]=summaries.emplace(fn.id.index(),std::nullopt);
    if (fn.external || fn.inline_imported || fn.native_extern || fn.c_variadic || fn.meta_inline ||
        (native_callback ? ((fn.function_abi!="\"C\"" && fn.function_abi!="\"system\"") || fn.parameters.size()!=1 ||
            !fn.parameters[0].type.pointer_depth || fn.parameters[0].type.reference_access) : !fn.function_abi.empty()) ||
        fn.program_lifetime_helper || fn.id==test_entry || primitives.contains(fn.id.index()) ||
        fn.blocks.size()!=1 || !fn.lifetime_transitions.empty() ||
        (!scalar(fn.return_type) && builtin(fn.return_type)!=K::kw_void)) return nullptr;
    for (const auto& parameter:fn.parameters)
        if (!scalar(parameter.type) || parameter.type.reference_access==3) return nullptr;
    const auto& block=fn.blocks.front();
    if (block.terminator.kind!=Term::Kind::Return || block.instructions.size()>256) return nullptr;
    for (const auto& event:fn.lifetime_ends) if (event.relocation_destination || event.block!=block.id || !event.address ||
        event.before_instruction>block.instructions.size() || event.member_index ||
        (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return nullptr;
    struct Local { Type type; bool live{true}; intermediate::Value::ID value; };
    std::map<usize,Local> locals;
    std::map<usize,Type> values;
    LinearSummary plan;
    bool callback_address=false;
    const auto available=[&](intermediate::Value::ID id){return id && values.contains(id.index());};
    const auto define=[&](const I& ins) {
        return ins.result && !locals.contains(ins.result.index()) && values.emplace(ins.result.index(),ins.type).second;
    };
    for (usize index=0;index<=block.instructions.size();++index) {
        for (const auto& event:fn.lifetime_ends) if (event.before_instruction==index) {
            auto local=locals.find(event.address.index());
            // Every elided endpoint has only compiler-owned, nonescaping
            // scalar storage. Its destruction cannot affect caller memory.
            if (local==locals.end()) return nullptr;
            local->second.live=false;++plan.elided;
        }
        if (index==block.instructions.size()) break;
        const auto& ins=block.instructions[index];
        if (ins.kind==I::Kind::Allocate) {
            auto type=ins.type;
            if (!type.pointer_depth) return nullptr;
            type.remove_pointers();
            if (!ins.result || ins.boolean || !scalar(ins.operand_type) || !size(ins.operand_type) ||
                !same_object_type(type,ins.operand_type) || values.contains(ins.result.index()) ||
                !locals.emplace(ins.result.index(),Local{ins.operand_type}).second) return nullptr;
            ++plan.elided;continue;
        }
        if ((ins.kind==I::Kind::Load || ins.kind==I::Kind::Store) && !ins.arguments.empty() && ins.arguments.front()) {
            auto local=locals.find(ins.arguments.front().index());
            if (local!=locals.end()) {
                auto& cell=local->second;
                if (!cell.live || !same_object_type(cell.type,ins.type)) return nullptr;
                if (ins.kind==I::Kind::Store) {
                    if (ins.result || ins.arguments.size()!=2 || !available(ins.arguments[1]) ||
                        !same_object_type(values.at(ins.arguments[1].index()),ins.type)) return nullptr;
                    cell.value=ins.arguments[1];
                } else {
                    if (ins.arguments.size()!=1 || !cell.value || !define(ins)) return nullptr;
                    // A load of an ordinary scalar cell returns its stored
                    // value (and original symbolic/provenance identity).
                    plan.actions.push_back({&ins,cell.value});
                }
                ++plan.elided;continue;
            }
        }
        // No local address can be passed to another operation. The only
        // allowed uses were the loads and stores handled above.
        for (auto argument:ins.arguments) if (!available(argument)) return nullptr;
        switch (ins.kind) {
        case I::Kind::Parameter:
            if (ins.parameter_index>=fn.parameters.size() || ins.type!=fn.parameters[ins.parameter_index].type || !ins.arguments.empty()) return nullptr;
            break;
        case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::NullPointer:case I::Kind::ZeroInitialize:
        case I::Kind::Floating:case I::Kind::SizeOf:case I::Kind::AlignOf:
            if (!scalar(ins.type)) return nullptr;
            break;
        case I::Kind::Binary:case I::Kind::Conversion:
            if (!scalar(ins.type) || !scalar(ins.operand_type)) return nullptr;
            break;
        case I::Kind::Load:
            if (!scalar(ins.type) || ins.arguments.size()!=1) return nullptr;
            break;
        case I::Kind::Store:
            if (!scalar(ins.type) || ins.arguments.size()!=2 || ins.result) return nullptr;
            plan.writes_external=true;
            break;
        case I::Kind::FieldAddress: {
            const auto* cls=program.find(ins.operand_type.class_type);
            if (!record(ins.operand_type) || !cls || ins.field_index>=cls->fields.size() || ins.arguments.size()!=1 || !ins.type.pointer_depth) return nullptr;
            break;
        }
        case I::Kind::PointerOffset:
            if (!ins.type.pointer_depth || ins.arguments.size()!=2) return nullptr;
            break;
        case I::Kind::FunctionAddress:
            if (native_callback || !ins.callee || !ins.type.pointer_depth || !ins.arguments.empty()) return nullptr;
            callback_address=true;
            break;
        case I::Kind::Call: {
            if (native_callback || !ins.callee) return nullptr;
            const auto operation=primitives.find(ins.callee.index());
            const auto* callee=program.find(ins.callee);
            if (!callee || ins.arguments.size()!=callee->parameters.size()) return nullptr;
            if (wait_forwarding) {
                if (!native_wait_forwarding_target(*callee)) return nullptr;
            } else if (operation==primitives.end() ||
                (operation->second.kind!=Primitive::Kind::Spawn && operation->second.kind!=Primitive::Kind::Join &&
                 operation->second.kind!=Primitive::Kind::Release)) return nullptr;
            for (usize i=0;i<ins.arguments.size();++i)
                if (!same_object_type(values.at(ins.arguments[i].index()),callee->parameters[i].type)) return nullptr;
            if (!same_object_type(ins.type,callee->return_type)) return nullptr;
            plan.thread_transition=true;plan.writes_external=true;
            break;
        }
        default:return nullptr;
        }
        if (ins.kind!=I::Kind::Store && !(ins.kind==I::Kind::Call && builtin(ins.type)==K::kw_void) && !define(ins)) return nullptr;
        plan.actions.push_back({&ins,{}});
    }
    if (block.terminator.value) {
        if (!available(block.terminator.value) || !same_object_type(values.at(block.terminator.value.index()),fn.return_type)) return nullptr;
    } else if (builtin(fn.return_type)!=K::kw_void) return nullptr;
    if (callback_address && !plan.thread_transition) return nullptr;
    if (plan.thread_transition) {
        bool spawn_or_join=false;
        std::map<usize,usize> callback_origins;
        std::set<usize> escaped_callbacks;
        for (const auto& action:plan.actions) {
            const auto& ins=*action.instruction;
            if (action.forwarded) {
                if (auto at=callback_origins.find(action.forwarded.index());at!=callback_origins.end())
                    callback_origins.emplace(ins.result.index(),at->second);
                continue;
            }
            if (ins.kind==I::Kind::Parameter) {
                const auto* type=program.find(ins.type.class_type);
                if (ins.type.pointer_depth==1 && type && type->function_signature)
                    callback_origins.emplace(ins.result.index(),ins.parameter_index);
            }
            if (ins.kind==I::Kind::Conversion && ins.type.pointer_depth==1 && ins.arguments.size()==1) {
                if (auto at=callback_origins.find(ins.arguments[0].index());at!=callback_origins.end())
                    callback_origins.emplace(ins.result.index(),at->second);
                continue;
            }
            const Primitive* primitive=nullptr;
            if (ins.kind==I::Kind::Call) {
                if (wait_forwarding) {
                    const auto* callee=program.find(ins.callee);
                    if (!callee || !native_wait_forwarding_target(*callee)) return nullptr;
                    spawn_or_join=true;
                } else {
                    primitive=&primitives.at(ins.callee.index());
                    spawn_or_join|=primitive->kind==Primitive::Kind::Spawn || primitive->kind==Primitive::Kind::Join;
                }
            }
            for (usize i=0;i<ins.arguments.size();++i) if (auto at=callback_origins.find(ins.arguments[i].index());at!=callback_origins.end()) {
                if (primitive && primitive->kind==Primitive::Kind::Spawn && i==primitive->source_parameter)
                    plan.spawn_callback_parameters.insert(at->second);
                else escaped_callbacks.insert(at->second);
            }
        }
        if (!spawn_or_join) return nullptr;
        if (block.terminator.value) if (auto at=callback_origins.find(block.terminator.value.index());at!=callback_origins.end())
            escaped_callbacks.insert(at->second);
        for (auto parameter:escaped_callbacks) plan.spawn_callback_parameters.erase(parameter);
    }
    // Even a direct read without scratch storage benefits from avoiding a
    // complete per-call scan of all caller-owned regions.
    slot->second=std::move(plan);
    if (native_callback) ++callback_summary_builds;
    else if (slot->second->thread_transition) ++thread_summary_builds;
    else ++linear_summary_builds;
    return &*slot->second;
}

std::optional<ThreadContract> Engine::infer_thread_contract(const Function& fn,bool wait_forwarding) {
    if (!static_contracts || !fn.exported || fn.external || fn.inline_imported || fn.native_extern ||
        !fn.function_abi.empty() || !fn.declaration.index || !fn.template_arguments.empty() || !fn.owner_arguments.empty() ||
        fn.meta_inline || fn.c_variadic || fn.program_lifetime_helper || !program.globals.empty() || !program.startup_functions.empty() ||
        !program.native_links.empty() || !program.native_objects.empty() || !program.foreign_sources.empty() || !sources.library_dependencies().empty() ||
        !sources.contains(fn.span.file) || sources.get(fn.span.file).imported_library_source || !sources.get(fn.span.file).library_owner.empty()) return {};
    const auto* plan=linear_summary(fn,false,wait_forwarding);
    if (!plan || !plan->thread_transition) return {};
    using Role=ThreadContract::Argument;
    using Kind=ThreadContract::ArgumentKind;
    std::map<usize,Role> roles;
    std::set<usize> returned;
    std::optional<ThreadContract> contract;
    const NativeMangler mangler(program,identifiers);
    for (const auto& action:plan->actions) {
        const auto& ins=*action.instruction;
        if (action.forwarded) {
            if (auto at=roles.find(action.forwarded.index());at!=roles.end()) roles.emplace(ins.result.index(),at->second);
            else if (returned.contains(action.forwarded.index())) returned.insert(ins.result.index());
            else return {};
            continue;
        }
        if (ins.kind==I::Kind::Parameter) {
            roles.emplace(ins.result.index(),Role{Kind::Parameter,ins.parameter_index,0});continue;
        }
        if (ins.kind==I::Kind::NullPointer) {
            roles.emplace(ins.result.index(),Role{Kind::Null,0,0});continue;
        }
        if (ins.kind==I::Kind::Integer || ins.kind==I::Kind::Boolean) {
            i64 number=ins.boolean?1:0;
            if (ins.kind==I::Kind::Integer) {
                auto digits=ins.integer;const auto radix=core::normalize_integer_digits(digits);
                const auto [end,error]=std::from_chars(digits.data(),digits.data()+digits.size(),number,radix);
                if (error!=std::errc{} || end!=digits.data()+digits.size()) return {};
            }
            roles.emplace(ins.result.index(),Role{Kind::Integer,0,number});continue;
        }
        if (ins.kind==I::Kind::Conversion && ins.arguments.size()==1) {
            const auto arg=ins.arguments[0].index();
            if (auto at=roles.find(arg);at!=roles.end()) {
                if (at->second.kind!=Kind::Null && !same_object_type(ins.type,ins.operand_type)) return {};
                roles.emplace(ins.result.index(),at->second);continue;
            }
            if (returned.contains(arg) && ins.type==ins.operand_type) {returned.insert(ins.result.index());continue;}
            return {};
        }
        if (ins.kind!=I::Kind::Call || contract || !ins.result) return {};
        const auto operation=primitives.find(ins.callee.index());
        const auto* callee=program.find(ins.callee);
        if (!callee || !callee->external || fn.return_type!=callee->return_type) return {};
        if (wait_forwarding) {
            if (!native_wait_forwarding_target(*callee) || !sources.contains(callee->span.file) ||
                sources.get(callee->span.file).imported_library_source || !sources.get(callee->span.file).library_owner.empty()) return {};
        } else if (operation==primitives.end() || callee->abstract_contract ||
            (operation->second.kind!=Primitive::Kind::Spawn && operation->second.kind!=Primitive::Kind::Join)) return {};
        ThreadContract candidate;
        candidate.wrapper_signature=mangler.function(fn);candidate.callee_signature=mangler.function(*callee);
        candidate.callee_abi=callee->function_abi;candidate.abstract_wait=wait_forwarding;
        candidate.spawn=!wait_forwarding && operation->second.kind==Primitive::Kind::Spawn;
        for (usize index=0;index<ins.arguments.size();++index) {
            const auto at=roles.find(ins.arguments[index].index());if (at==roles.end()) return {};
            const auto& role=at->second;const auto type=callee->parameters[index].type;
            if (role.kind==Kind::Parameter) {
                if (role.parameter>=fn.parameters.size() || !same_object_type(fn.parameters[role.parameter].type,type)) return {};
            } else if (role.kind==Kind::Null) {if (!type.pointer_depth) return {};}
            else {
                const auto range=numeric_type_range(type);
                if (type.pointer_depth || !integer_width(builtin(type),program.target_layout.pointer_size) ||
                    (range.low_known && role.number<range.low) || (range.high_known && role.number>range.high)) return {};
            }
            if (candidate.spawn && index==operation->second.source_parameter) {
                if (role.kind!=Kind::Parameter || !plan->spawn_callback_parameters.contains(role.parameter)) return {};
                candidate.callback_parameter=role.parameter;
            }
            candidate.arguments.push_back(role);
        }
        if (candidate.spawn && !candidate.callback_parameter) return {};
        returned.insert(ins.result.index());contract=std::move(candidate);
    }
    if (!contract || !fn.blocks.front().terminator.value || !returned.contains(fn.blocks.front().terminator.value.index())) return {};
    return contract;
}

std::vector<Outcome> Engine::imported_thread_call(const Function& fn,const ThreadContract& contract,State state,
    const std::vector<Value>& args,Id caller_frame,SourceSpan span) {
    const NativeMangler mangler(program,identifiers);
    if (!fn.external || fn.inline_imported || fn.native_extern || !fn.function_abi.empty() || fn.c_variadic ||
        args.size()!=fn.parameters.size() || mangler.function(fn)!=contract.wrapper_signature)
        fail(span,"producer-verified thread contract does not match the caller signature");
    const Function* callee=nullptr;
    for (const auto& candidate:program.functions) if (candidate.id &&
        (contract.abstract_wait?native_wait_forwarding_target(candidate):primitives.contains(candidate.id.index())) &&
        candidate.function_abi==contract.callee_abi && mangler.function(candidate)==contract.callee_signature) {
        if (callee) fail(span,"producer-verified thread contract has an ambiguous native binding");
        callee=&candidate;
    }
    if (!callee || callee->return_type!=fn.return_type || callee->parameters.size()!=contract.arguments.size())
        fail(span,"producer-verified thread contract has no matching native binding");
    if (contract.abstract_wait) {
        // Both declarations must be from the same exact producer CBI source.
        // An unrelated local native model with equal ABI/name is not evidence.
        if (contract.spawn || contract.callback_parameter || !sources.contains(fn.span.file) ||
            !sources.contains(callee->span.file))
            fail(span,"producer-verified native wait lacks its source-backed binding");
        const auto& wrapper=sources.get(fn.span.file);
        const auto& native=sources.get(callee->span.file);
        if (!wrapper.imported_library_source || !native.imported_library_source ||
            wrapper.library_owner.empty() || wrapper.library_owner!=native.library_owner)
            fail(span,"producer-verified native wait requires its original imported abstract binding");
    } else {
        const auto& primitive=primitives.at(callee->id.index());
        if (primitive.kind!=(contract.spawn?Primitive::Kind::Spawn:Primitive::Kind::Join))
            fail(span,"producer-verified thread contract has different native effects");
    }
    check_call_inputs(fn,state,args,span);
    std::vector<Value> actual;
    for (usize index=0;index<contract.arguments.size();++index) {
        const auto& role=contract.arguments[index];const auto type=callee->parameters[index].type;
        Value value;value.type=type;
        switch (role.kind) {
        case ThreadContract::ArgumentKind::Parameter:
            if (role.parameter>=args.size() || !same_object_type(fn.parameters[role.parameter].type,type))
                fail(span,"producer-verified thread contract argument role mismatch");
            value=args[role.parameter];value.type=type;break;
        case ThreadContract::ArgumentKind::Null:
            if (!type.pointer_depth) fail(span,"producer-verified thread contract null role mismatch");
            value.address.kind=AddressKind::Null;value=state.remember(std::move(value));break;
        case ThreadContract::ArgumentKind::Integer:
            if (type.pointer_depth || !integer_width(builtin(type),program.target_layout.pointer_size))
                fail(span,"producer-verified thread contract literal role mismatch");
            value.range=Interval::constant(role.number);value=state.remember(std::move(value));break;
        }
        actual.push_back(std::move(value));
    }
    state.effects.push_back(contract.abstract_wait?"apply producer-verified native wait forwarding transition":"apply producer-verified native thread forwarding transition");
    return call(*callee,std::move(state),actual,caller_frame,span);
}

std::vector<Outcome> Engine::apply_linear_summary(const Function& fn,const LinearSummary& plan,
    State state,const std::vector<Value>& args,SourceSpan span,bool native_callback,Id caller_frame) {
    budget(span);
    if (args.size()!=fn.parameters.size()) fail(span,"function body or parameter contract is incomplete");
    if (native_callback) {
        if (!state.child_first_id || state.child_entry!=fn.id || args.size()!=1 ||
            (args[0].address.kind!=AddressKind::Null && args[0].address.kind!=AddressKind::Region))
            fail(span,"native callback summary requires its exact modeled spawn context");
        if (args[0].address.kind==AddressKind::Region) {
            auto root=args[0].address.region;
            while (state.regions.at(root).backing || state.regions.at(root).parent) {
                const auto& region=state.regions.at(root);root=region.backing?region.backing:region.parent;
            }
            if (root!=state.child_context && !state.child_graph_roots.contains(root))
                fail(span,"native callback summary requires its established reachable context graph");
        }
    }
    if (std::find(call_stack.begin(),call_stack.end(),fn.id)!=call_stack.end())
        fail(span,"recursive function requires a converged recursive state summary");
    contextual_calls.insert(fn.id.index());
    call_stack.push_back(fn.id);
    struct Pop { std::vector<Function::ID>& stack;~Pop(){stack.pop_back();} } pop{call_stack};
    Frame frame;frame.id=state.fresh();frame.arguments=args;
    check_call_inputs(fn,state,args,span);
    if (plan.thread_transition) {
        struct Path { State state; Frame frame; };
        std::vector<Path> paths;
        paths.push_back({std::move(state),std::move(frame)});
        for (const auto& action:plan.actions) {
            const auto& ins=*action.instruction;
            std::vector<Path> next;
            for (auto& path:paths) {
                budget(ins.span);
                if (ins.kind==I::Kind::Call) {
                    const auto* callee=program.find(ins.callee);
                    if (!callee || !primitives.contains(callee->id.index())) fail(ins.span,"thread transition lost its verified native binding");
                    std::vector<Value> actual;
                    for (auto argument:ins.arguments) actual.push_back(lookup(path.frame,argument));
                    auto outcomes=call(*callee,std::move(path.state),actual,path.frame.id,ins.span);
                    if (outcomes.size()>1) {this->paths+=outcomes.size()-1;budget(ins.span);}
                    for (auto& outcome:outcomes) {
                        if (outcome.terminated) fail(ins.span,"thread transition has an unsupported termination outcome");
                        auto branch=path.frame;
                        assign(branch,ins.result,std::move(outcome.result));
                        next.push_back({std::move(outcome.state()),std::move(branch)});
                    }
                } else {
                    if (action.forwarded) {
                        auto value=lookup(path.frame,action.forwarded);value.type=ins.type;
                        assign(path.frame,ins.result,std::move(value));
                    } else instruction(fn,ins,path.state,path.frame);
                    next.push_back(std::move(path));
                }
            }
            paths=std::move(next);
        }
        std::vector<Outcome> outcomes;
        const auto& term=fn.blocks.front().terminator;
        for (auto& path:paths) {
            Outcome outcome{std::move(path.state),lookup(path.frame,term.value),false,term.span};
            check_call_result(fn,outcome,path.frame.id);
            leave_frame(outcome.state(),path.frame.id,caller_frame,outcome.result,term.span,false);
            outcomes.push_back(std::move(outcome));
        }
        ++thread_summary_uses;thread_summary_elided+=plan.elided;
        return outcomes;
    }
    for (const auto& action:plan.actions) {
        const auto& ins=*action.instruction;budget(ins.span);
        if (action.forwarded) {
            auto value=lookup(frame,action.forwarded);value.type=ins.type;
            assign(frame,ins.result,std::move(value));
        } else instruction(fn,ins,state,frame);
    }
    const auto& term=fn.blocks.front().terminator;
    Outcome outcome{std::move(state),lookup(frame,term.value),false,term.span};
    check_call_result(fn,outcome,frame.id);
    // The classification proves no allocation, release, ownership change,
    // or escape of local storage remains in the transition. Reads and
    // writes to caller memory have already been checked in program order.
    if (native_callback) {++callback_summary_uses;callback_summary_elided+=plan.elided;}
    else {++linear_summary_uses;linear_summary_elided+=plan.elided;}
    return single_outcome(std::move(outcome));
}

// The caller was suspended before first_fresh. Its frame cannot contain a
// freshly created identity except through a returned value or a side effect
// on existing storage. Keep every pre-entry identity, and close reachability
// from actual surviving data/obligations through every fresh symbol/region.
// This removes only unreachable proof history, never reuses IDs, merges two
// states, changes a retained interval, or invents a source call summary.
void Engine::project_closed_call(Outcome& outcome,Id first_fresh,const std::vector<Value>& args,bool startup_root) {
    auto& state=outcome.state();
    // Only the explicit generated startup-to-CRT-entry transition has no
    // suspended caller frame or unfinished initializer. The ordinary call
    // boundary keeps all pre-entry identities exactly as before.
    if (startup_root && (first_fresh!=1 || !call_stack.empty() || !active_invocations.empty())) return;
    const bool startup_trace=startup_root && std::getenv("CRUCIBLE_STARTUP_ROOT_PROJECTION_TRACE");
    const bool startup_disabled=startup_root && (std::getenv("CRUCIBLE_DISABLE_STARTUP_ROOT_PROJECTION") ||
        std::getenv("CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION"));
    if (startup_disabled && !startup_trace) return;
    if (projection_ambiguous_observer && std::getenv("CRUCIBLE_PROOF_FRAME_PROJECTION_TRACE"))
        std::fprintf(stderr,"PROOF_FRAME_PROJECTION hold ambiguous-native-observer\n");
    if ((!startup_root && projection_ambiguous_observer) || outcome.terminated || outcome.abstract_helper_context || !state.running_program || state.infer_requirements ||
        state.independent_library_globals || state.infer_independent_object_end || state.normal_termination ||
        !state.loop_read_bounds.empty() || !state.inferred_byte_effects.empty() || !state.inferred_independent_object_ends.empty() ||
        state.has_children() || state.child_first_id || state.child_context || state.current_thread_identity || state.child_entry ||
        !state.child_graph_roots.empty() || !state.child_graph_regions.empty() || !state.child_shared_mutex_regions.empty() ||
        !state.native_thread_observations.empty() || !state.mutexes.empty() || !state.protected_by.empty() ||
        !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() || !state.lock_order.empty() ||
        !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() || !state.abstract_fields.empty() ||
        !state.abstract_distinct.empty() || !state.pending_relinquish.empty() || !state.native_window_classes.empty() ||
        state.native_window_class_effect || !state.native_window_class_encodings.empty() || receiver_trace || retry_trace ||
        progress_probe_depth || scalar_partition_probe_depth || independent_object_inference_probe_depth ||
        state.next_id<=first_fresh+1) return;
    // A native-held mutable local created during the call can be used as an
    // indirect publication container after its first observation. Even if
    // its source-level cell was cleared or ended, retain this call's history.
    // Earlier live mutable containers are checked at actual call entry.
    // A source-global store is conservatively tracked as native publication
    // by the existing proof domain. At this *root boundary only*, distinguish
    // its exact existing receipt from an actual foreign-held mutable slot.
    // Every exposed region remains a non-retireable root, including dead
    // allocations; do not clear a semantic exposure or infer nonretention.
    const bool closed_startup_publications=startup_root && native_borrows_available && native_abort_isolation_available &&
        !state.native_unknown_global_observer && !state.native_abort_observer &&
        std::none_of(program.functions.begin(),program.functions.end(),[](const auto& function) {
            return !function.external && function.exported && (function.native_extern || !function.function_abi.empty());
        }) && std::all_of(projection_mutable_exposures.begin(),projection_mutable_exposures.end(),[&](Id id) {
            const auto found=state.regions.find(id);
            if (found==state.regions.end()) return false;
            const auto& region=found->second;
            const auto root=state.regions.find(region.native_global_publication);
            return region.native_exposed && !region.native_global_publication_blocked &&
                root!=state.regions.end() && internal_source_global(state,root->first) &&
                !root->second.native_exposed && !root->second.native_global_publication_blocked;
        });
    const bool publication_blocked=projection_ambiguous_observer ||
        (!closed_startup_publications && projection_mutable_exposures.lower_bound(first_fresh)!=projection_mutable_exposures.end());
    if (publication_blocked && !startup_trace) {
        if (std::getenv("CRUCIBLE_PROOF_FRAME_PROJECTION_TRACE"))
            std::fprintf(stderr,"PROOF_FRAME_PROJECTION hold newly-exposed-mutable-container\n");
        return;
    }
    // Tiny value-only calls need no full old-state traversal. Their few
    // symbols will be collected with the next enclosing nontrivial call.
    // Any fresh local storage still warrants projection, even for a tiny call.
    if (state.next_id-first_fresh<32 && state.regions.lower_bound(first_fresh)==state.regions.end()) return;
    std::set<Id> retained;
    std::vector<Id> work;
    const auto mark=[&](Id id) {
        if (id>=first_fresh && retained.insert(id).second) work.push_back(id);
    };
    const auto marked=[&](Id id) {return id<first_fresh || retained.contains(id);};
    const auto affine=[&](const AffineBound& bound) {for (const auto& [id,coefficient]:bound.terms) mark(id);};
    // Shared Value snapshots are immutable during projection. Walk the
    // actual nested values without recursive native-stack depth.
    std::vector<const Value*> values;
    const auto trace_value=[&](const Value& value) {
        values.push_back(&value);
        while (!values.empty()) {
            const auto* v=values.back();values.pop_back();
            mark(v->symbol);mark(v->address.region);mark(v->address.offset_symbol);mark(v->address.scalar_lifetime);mark(v->address.sum_generation);
            mark(v->diagnostic_pointer_slot);mark(v->diagnostic_pointer_origin);
            if (v->address.prefix_origin) affine(*v->address.prefix_origin);
            if (v->condition) {mark(v->condition->left);mark(v->condition->right);}
            if (v->numeric_origin) {mark(v->numeric_origin->left);mark(v->numeric_origin->right);}
            if (v->payload) values.push_back(v->payload.get());
            if (v->record_elements) for (const auto& [index,member]:*v->record_elements) values.push_back(&member);
            if (v->array_elements) for (const auto& [index,member]:*v->array_elements) values.push_back(&member);
        }
    };
    const auto trace_region=[&](const Region& region) {
        mark(region.parent);mark(region.backing);mark(region.occupant);mark(region.native_global_publication);mark(region.sum_generation);
        mark(region.extent_symbol);mark(region.alignment_symbol);mark(region.native_entry_argv_count);
        mark(region.native_entry_string_source);mark(region.quantified_index);
        mark(region.owner_overwrite_replacement);mark(region.alias_assignment_slot);mark(region.first_release_slot);
        for (const auto& [index,field]:region.fields) mark(field);
        for (const auto& [offset,object]:region.object_regions) mark(object);
        for (const auto& [offset,generation]:region.scalar_lifetimes) mark(generation);
        for (const auto& [offset,cell]:region.cells) trace_value(cell.value);
        for (const auto& [index,cell]:region.symbolic_cells) {mark(index);trace_value(cell.value);}
        for (const auto& range:region.initialized_ranges) mark(range.count_symbol);
        if (region.terminated_string) {
            mark(region.terminated_string->length);
            for (const auto& [offset,suffix]:region.terminated_string->suffixes) {mark(suffix.length);mark(suffix.terminator);}
        }
        if (region.typed_prefix) {
            affine(region.typed_prefix->count);affine(region.typed_prefix->initialized);mark(region.typed_prefix->generation);
        }
        for (const auto& retired:region.retired_prefixes) {
            affine(retired.first);affine(retired.last);mark(retired.generation);
        }
        if (region.class_tail) {mark(region.class_tail->end_symbol);trace_value(region.class_tail->prototype);}
        if (region.native_opaque) {
            mark(region.native_opaque->generation);
            for (auto id:region.native_opaque->retained_storage) mark(id);
            for (auto id:region.native_opaque->retained_handles) mark(id);
        }
        for (auto id:region.possible_releases) mark(id);
    };
    const auto retireable=[&](Id id,const Region& region) {
        // Never erase a native/foreign/resource identity, a still-live or
        // unresolved object, a debt, a potentially escaped local, or a new
        // semantic child with backing/ownership in the older caller frame.
        return id>=first_fresh && !projection_exposed_regions.contains(id) && region.kind==RegionKind::Stack && region.alive==Liveness::Dead &&
            region.owner_frame>=first_fresh && (!region.storage_frame || region.storage_frame>=first_fresh) &&
            !region.native_exposed && !region.native_global_publication && !region.native_global_publication_blocked &&
            !region.compact_array_blocked && !region.native_module_lease && !region.borrowed_value && !region.foreign_consumed &&
            !region.failure_storage && !region.declared_bytes && !region.has_objects() &&
            !region.quantified_read_origin && !region.requires_explicit_backing;
    };
    // All non-candidate regions survive; all historical caller identities
    // survive. Scan their actual payloads, including replaced old pointer
    // slots now designating a newly created object.
    for (const auto& [id,region]:state.regions) if (!retireable(id,region)) {
        mark(id);if (id<first_fresh) trace_region(region);
    }
    const auto old_symbols_end=state.symbols.lower_bound(first_fresh);
    for (auto at=state.symbols.begin();at!=old_symbols_end;++at) trace_value(at->second);
    const auto old_offsets_end=state.pointer_offsets.lower_bound(first_fresh);
    for (auto at=state.pointer_offsets.begin();at!=old_offsets_end;++at) affine(at->second);
    for (const auto& value:args) trace_value(value);
    trace_value(outcome.result);
    for (const auto& [slot,id]:state.global_slots) mark(id);
    for (const auto& [id,index]:state.parameter_symbols) mark(id);
    for (auto id:state.parameter_member_symbols) mark(id);
    if (startup_root) {
        for (const auto& [id,ranges]:state.integer_disjunctions) mark(id);
        for (const auto& [id,relation]:state.unary_scalar_relations) {mark(id);mark(relation.input);}
    }
    // Do not lose existing expression reuse evidence. Its bounded cache
    // encodes [kind,op,left-is-symbol,left,right-is-symbol,right].
    for (const auto& [key,id]:state.integer_expression_values) {
        mark(id);if (key[2]) mark(key[3]);if (key[4]) mark(key[5]);
    }
    // Preserve every exact disjointness witness. Numeric order is transitive:
    // retain the entire connected component of any reachable endpoint, even
    // if its proof uses an otherwise dead intermediate symbolic value.
    for (const auto& [a,b]:state.disjoint) {mark(a);mark(b);}
    std::map<Id,std::vector<Id>> related;
    const auto relations=[&](const auto& edges) {
        for (const auto& [a,b]:edges) {
            if (a<first_fresh) {mark(b);continue;}
            if (b<first_fresh) {mark(a);continue;}
            related[a].push_back(b);related[b].push_back(a);
        }
    };
    relations(state.less_equal);relations(state.strict_less);
    for (usize index=0;index<work.size();++index) {
        const auto id=work[index];
        if (const auto found=state.regions.find(id);found!=state.regions.end()) trace_region(found->second);
        if (const auto found=state.symbols.find(id);found!=state.symbols.end()) trace_value(found->second);
        if (const auto found=state.unary_scalar_relations.find(id);found!=state.unary_scalar_relations.end()) mark(found->second.input);
        if (const auto found=state.pointer_offsets.find(id);found!=state.pointer_offsets.end()) affine(found->second);
        if (const auto found=related.find(id);found!=related.end()) for (auto peer:found->second) mark(peer);
    }
    const auto prior_regions=state.regions.size(),prior_symbols=state.symbols.size();
    if (startup_trace) {
        usize live=0,dead=0,kept_dead=0,kept_regions=0,kept_symbols=0;
        for (const auto& [id,region]:state.regions) {
            live+=region.alive==Liveness::Live;dead+=region.alive==Liveness::Dead;
            kept_regions+=marked(id);kept_dead+=marked(id) && region.alive==Liveness::Dead;
        }
        for (const auto& [id,value]:state.symbols) kept_symbols+=marked(id);
        if (std::getenv("CRUCIBLE_EXPOSURE_ORIGIN_TRACE")) for (auto id:projection_mutable_exposures) {
            const auto found=state.regions.find(id);
            if (found==state.regions.end()) continue;
            const auto& region=found->second;const auto root=state.regions.find(region.native_global_publication);
            std::fprintf(stderr,"STARTUP_PUBLICATION_WITNESS id=%llu published_root=%llu source=%d exposed=%d blocked=%d root_exposed=%d root_blocked=%d unknown=%d abort_observer=%d\n",
                static_cast<unsigned long long>(id),static_cast<unsigned long long>(region.native_global_publication),
                root!=state.regions.end() && internal_source_global(state,root->first),region.native_exposed,region.native_global_publication_blocked,
                root!=state.regions.end() && root->second.native_exposed,root!=state.regions.end() && root->second.native_global_publication_blocked,
                state.native_unknown_global_observer,state.native_abort_observer);
        }
        std::fprintf(stderr,"STARTUP_ROOT_PROJECTION regions=%zu live=%zu dead=%zu retained=%zu retained_dead=%zu symbols=%zu retained_symbols=%zu exposed=%zu mutable_exposed=%zu ambiguous=%d blocked=%d disabled=%d\n",
            prior_regions,live,dead,kept_regions,kept_dead,prior_symbols,kept_symbols,
            projection_exposed_regions.size(),projection_mutable_exposures.size(),projection_ambiguous_observer,publication_blocked,startup_disabled);
    }
    if (publication_blocked || startup_disabled) return;
    const auto prune=[&](auto& entries) {
        for (auto at=entries.lower_bound(first_fresh);at!=entries.end();) {
            if (!marked(at->first)) at=entries.erase(at);else ++at;
        }
    };
    prune(state.regions);prune(state.symbols);prune(state.intervals);prune(state.integer_disjunctions);prune(state.unary_scalar_relations);prune(state.pointer_offsets);
    const auto prune_order=[&](auto& edges) {
        for (auto at=edges.begin();at!=edges.end();) {
            if (!marked(at->first) && !marked(at->second)) at=edges.erase(at);else ++at;
        }
    };
    prune_order(state.less_equal);prune_order(state.strict_less);
    projected_regions+=prior_regions-state.regions.size();projected_symbols+=prior_symbols-state.symbols.size();
    if (std::getenv("CRUCIBLE_PROOF_FRAME_PROJECTION_TRACE")) {
        usize retained_exposed_dead=0;
        for (auto at=state.regions.lower_bound(first_fresh);at!=state.regions.end();++at)
            if (at->second.alive==Liveness::Dead && projection_exposed_regions.contains(at->first)) ++retained_exposed_dead;
        if (prior_regions!=state.regions.size() || prior_symbols!=state.symbols.size() || retained_exposed_dead)
            std::fprintf(stderr,"PROOF_FRAME_PROJECTION fresh=%llu regions=%zu->%zu symbols=%zu->%zu retained_exposed_dead=%zu\n",
                static_cast<unsigned long long>(first_fresh),prior_regions,state.regions.size(),prior_symbols,state.symbols.size(),retained_exposed_dead);
    }
}

std::vector<Outcome> Engine::call(const Function& fn, State state, const std::vector<Value>& args, Id caller, SourceSpan span) {
    const auto first_fresh=state.next_id;
    // Opt-out for an exact same-executable differential measurement. This
    // only retains more historical state; all existing safety checks remain.
    static const bool projection_disabled=std::getenv("CRUCIBLE_DISABLE_CLOSED_FRAME_PROJECTION")!=nullptr;
    const bool candidate=!projection_disabled && caller && !fn.external && !fn.abstract_contract && !fn.native_extern &&
        !fn.inline_imported && fn.function_abi.empty() && !fn.program_lifetime_helper && state.running_program && !state.infer_requirements;
    // A preexisting native-held mutable slot may retain a newly stored
    // pointer even if the source overwrites that slot again before return.
    const bool prior_mutable=candidate && std::any_of(projection_mutable_exposures.begin(),projection_mutable_exposures.end(),[&](Id id) {
        const auto found=state.regions.find(id);
        return found!=state.regions.end() && found->second.alive!=Liveness::Dead;
    });
    const bool project=candidate && !projection_ambiguous_observer && !prior_mutable;
    if (candidate && !project && std::getenv("CRUCIBLE_PROOF_FRAME_PROJECTION_TRACE"))
        std::fprintf(stderr,"PROOF_FRAME_PROJECTION hold %s\n",projection_ambiguous_observer?"ambiguous-native-observer":"prior-exposed-mutable-container");
    const auto finish=[&](std::vector<Outcome> outcomes) {
        if (project) for (auto& outcome:outcomes) {
            auto base=SuspendedStateStorage::shared_baseline(outcome.path);
            project_closed_call(outcome,first_fresh,args);
            SuspendedStateStorage::repack(outcome.path,std::move(base));
        }
        return outcomes;
    };
    if (unsupported_crt_callback_configuration(fn)) fail(span,"native CRT allocator callback configuration requires a checked interference contract");
    if (receiver_trace && (fn.external || fn.native_extern || fn.abstract_contract ||
        !fn.function_abi.empty() || fn.inline_imported || fn.program_lifetime_helper ||
        primitives.contains(fn.id.index())))
        fail(span,"receiver induction cannot execute an opaque or native transition");

    guard_native_stack(span);
    auto* call_stats=profile?profile->callee(fn.id,identifiers.find(fn.name)):nullptr;
    if (call_stats) ++call_stats->dispatches;
    // No existing summary carries native callback registration effects or
    // interference. Replay actual source bodies while a class is retained.
    if (!state.native_window_classes.empty()) return invoke(fn,std::move(state),args,caller,span);
    // The local semantic body is the executable transition relation for now.
    // Summaries expose its requirements and effects; a future fixed-point
    // summary cache can replace this bounded instantiation, not weaken it.
    std::vector<std::pair<usize,Failure::InputWitness>> entry_pointers;
    if (!fn.external && fn.function_abi.empty() && span.file)
        for (usize index=0;index<args.size();++index)
            if (auto witness=input_witness(state,args[index])) entry_pointers.emplace_back(index,std::move(*witness));
    std::vector<std::pair<usize,Failure::IndexWitness>> entry_indices;
    if (!entry_pointers.empty())
        for (usize index=0;index<args.size();++index)
            if (auto witness=index_witness(state,args[index])) entry_indices.emplace_back(index,std::move(*witness));
    try {
        if (!receiver_trace) if (auto reused=reuse_scalar_summary(fn,state,args,span)) {
            if (call_stats) ++call_stats->scalar_summary_returns;
            return finish(std::move(*reused));
        }
        const bool native_callback=state.child_first_id && state.child_entry==fn.id;
        if (!receiver_trace) if (const auto* plan=linear_summary(fn,native_callback)) {
            if (call_stats) ++call_stats->linear_summary_calls;
            return finish(apply_linear_summary(fn,*plan,std::move(state),args,span,native_callback,caller));
        }
        // The region map already visits unique IDs in order. A set here
        // only adds allocations; the resulting IDs are iterated, never looked up.
        std::vector<Id> live;
        for (const auto& [id,region]:state.regions)
            if (region.alive==Liveness::Live && !region.discarded_range) live.push_back(id);
        guard_native_stack(span);
        // Keep the surrounding caller's invalidation diagnostics. The
        // source-only byte plan is sequential; contexts outside this first
        // slice continue through ordinary interpretation.
        const auto* bytes=(!receiver_trace && !state.has_children() && !state.child_first_id && state.mutexes.empty() &&
            state.held_mutexes.empty() && state.pending_mutex_acquires.empty() &&
            state.borrowed_native_regions.empty() && state.pending_relinquish.empty() &&
            state.loop_read_bounds.empty() && !scalar_partition_probe_depth)
            ? byte_replay_plan(fn):nullptr;
        if (bytes && call_stats) ++call_stats->byte_plan_calls;
        auto results=bytes?apply_byte_replay(fn,*bytes,std::move(state),args,caller,span):
            invoke(fn,std::move(state),args,caller,span);
        for (auto& result:results) for (auto id:live)
            SuspendedStateStorage::record_call_invalidation(result.path,id,span);
        return finish(std::move(results));
    }
    catch (Failure& failure) {
        // Preserve the actual unwind, innermost call first. Reanchor only
        // after independently checking which operation was an inferred
        // precondition of a successfully verified callee.
        std::optional<usize> input_parameter,index_parameter;
        if (failure.actual_input_predicate) {
            for (const auto& [index,witness]:entry_pointers)
                if (witness.same_input(failure.actual_input_predicate->input)) {
                    // More than one matching input may be aliased; report
                    // only the uniquely attributable parameter.
                    if (input_parameter) {input_parameter.reset();break;}
                    input_parameter=index;
                }
            if (failure.actual_input_predicate->index) {
                for (const auto& [index,witness]:entry_indices)
                    if (witness==*failure.actual_input_predicate->index) {
                        if (index_parameter) {index_parameter.reset();break;}
                        index_parameter=index;
                    }
                if (!index_parameter) input_parameter.reset();
            }
        }
        if (span.file) failure.calls.push_back({fn.id,span,input_parameter,index_parameter});
        throw;
    }
}

// Prove one ordinary acyclic progress region by replaying the complete
// widened iteration, including every native provider outcome and every real
// function return. This is not a native effect summary: the exact ordinary
// interpreter still checks each operation, and persistent state must satisfy
// the same invariant on EVERY backedge. Runtime code remains unchanged.
bool Engine::summarize_actual_progress_loop(const Function& fn,const State& state,const Frame& frame,
    Function::BasicBlock::ID header,std::vector<Outcome>& terminal_outcomes) {
    if (!state.integer_disjunctions.empty() || !state.unary_scalar_relations.empty()) return false;
    using Block=Function::BasicBlock::ID;
    const auto name=identifiers.find(fn.name);
    const auto* filter=std::getenv("CRUCIBLE_PROGRESS_TRACE");
    const bool tracing=filter && *filter && name.find(filter)!=std::string_view::npos;
    const auto decline=[&](int line) {
        if (tracing) std::fprintf(stderr,"PROOF_PROGRESS_TRACE function=%.*s header=%zu line=%d\n",
            static_cast<int>(name.size()),name.data(),header.index(),line);
        return false;
    };
    if (progress_probe_depth || retry_trace || receiver_trace || fn.abstract_contract || fn.external ||
        fn.native_extern || fn.inline_imported || !fn.function_abi.empty() || !state.running_program ||
        state.infer_requirements || state.independent_library_globals || state.infer_independent_object_end ||
        !state.loop_read_bounds.empty() || !state.inferred_byte_effects.empty() ||
        !state.inferred_independent_object_ends.empty() || state.has_children() || state.child_first_id ||
        state.child_context || state.current_thread_identity || !state.native_thread_observations.empty() ||
        !state.child_graph_roots.empty() || !state.child_graph_regions.empty() ||
        !state.child_shared_mutex_regions.empty() || !state.mutexes.empty() || !state.protected_by.empty() ||
        !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() || !state.lock_order.empty() ||
        !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() ||
        !state.abstract_fields.empty() || !state.abstract_distinct.empty() || !state.pending_relinquish.empty() ||
        !state.native_window_classes.empty() || state.native_window_class_effect ||
        !state.native_window_class_encodings.empty() || !frame.harness_snapshots.empty()) return decline(__LINE__);
    const auto& test=fn.blocks.at(header.index());
    if (test.instructions.empty() || test.terminator.kind!=Term::Kind::ConditionalBranch) return false;
    const auto& cmp=test.instructions.back();
    const auto kind=builtin(cmp.operand_type);
    if (cmp.kind!=I::Kind::Binary || cmp.operation!=K::punc_lchevron || cmp.result!=test.terminator.condition ||
        cmp.arguments.size()!=2 || cmp.operand_type.pointer_depth || cmp.operand_type.reference_access ||
        !integer_width(kind,program.target_layout.pointer_size) || signed_integer_kind(kind)) return false;
    const I* rank_load=nullptr;
    for (const auto& ins:test.instructions)
        if (ins.result==cmp.arguments[0]) rank_load=&ins;
    if (!rank_load || rank_load->kind!=I::Kind::Load || rank_load->arguments.size()!=1 ||
        !same_object_type(rank_load->type,cmp.operand_type)) return false;
    const auto rank_address=frame.values.find(rank_load->arguments[0].index());
    const auto old_limit=frame.values.find(cmp.arguments[1].index());
    if (rank_address==frame.values.end() || old_limit==frame.values.end()) return false;
    const auto& a=rank_address->second.address;
    if (a.kind!=AddressKind::Region || a.sum_member || a.offset_symbol || !a.offset.exact() || a.offset.low!=0 ||
        a.scalar_lifetime || a.prefix_origin || !state.regions.contains(a.region)) return false;
    const Id rank=a.region;
    const auto& slot=state.regions.at(rank);
    if (slot.kind!=RegionKind::Stack || slot.alive!=Liveness::Live || slot.nullness!=Nullness::NonNull ||
        slot.owner_frame!=frame.id || slot.storage_frame!=frame.id || slot.storage_ended || slot.native_exposed ||
        slot.read_only || !slot.readable || slot.parent || slot.backing || slot.placement_object || slot.occupant ||
        slot.has_objects() || slot.declared_bytes || slot.discarded_range || !slot.fields.empty() ||
        !slot.scalar_lifetimes.empty() || !slot.ended_objects.empty() || !slot.symbolic_cells.empty() ||
        !slot.initialized_ranges.empty() || slot.cells.size()!=1 || !slot.cells.contains(0) ||
        !same_object_type(slot.object_type,rank_load->type) || !same_object_type(slot.cells.at(0).type,rank_load->type))
        return decline(__LINE__);
    const auto bound=state.interval(old_limit->second),base=state.interval(slot.cells.at(0).value);
    // The previous actual guard supplies only a candidate mathematical cap;
    // it is not assumed to be the new guard or a stable input. Actual replay
    // must establish preservation and the cap on every backedge.
    if (!bound.exact() || !base.bounded() || base.low<0 || base.high>bound.low || bound.low<=base.low) return false;
    // Starting at this header, cut its backedge and require the WHOLE
    // remainder (including side returns) to be acyclic. No nested or sibling
    // loop is skipped, and all values defined in the slice are re-evaluated.
    std::set<usize> reachable{header.index()},defs;
    std::vector<Block> work{header};
    std::map<usize,std::vector<usize>> edges;
    unsigned backedges=0,calls=0;
    while (!work.empty()) {
        const auto block=work.back();work.pop_back();
        if (reachable.size()>128) return false;
        const auto& body=fn.blocks.at(block.index());
        for (const auto& ins:body.instructions) {
            if (ins.result) defs.insert(ins.result.index());
            if (ins.kind==I::Kind::Call) {
                // Only attempt this costlier full-path induction for loops
                // that actually call a tagged-result provider. Scalar-only
                // loops retain their existing specialized induction paths.
                const auto* cls=program.find(ins.type.class_type);
                if (cls && !ins.type.pointer_depth && cls->result_type) ++calls;
            }
        }
        const auto edge=[&](Block target) {
            if (!target || target.index()>=fn.blocks.size()) return false;
            if (target==header) {++backedges;return true;}
            edges[block.index()].push_back(target.index());
            if (reachable.insert(target.index()).second) work.push_back(target);
            return true;
        };
        const auto& term=body.terminator;
        if ((term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) && !edge(term.target)) return false;
        if (term.kind==Term::Kind::ConditionalBranch && !edge(term.alternate_target)) return false;
    }
    if (!backedges || !calls || defs.contains(rank_load->arguments[0].index())) return false;
    std::map<usize,usize> indegree;
    for (auto block:reachable) indegree.emplace(block,0);
    for (const auto& [from,to]:edges) for (auto next:to) ++indegree.at(next);
    std::vector<usize> ready;
    for (const auto& [block,degree]:indegree) if (!degree) ready.push_back(block);
    usize visited=0;
    while (!ready.empty()) {
        const auto block=ready.back();ready.pop_back();++visited;
        for (auto next:edges[block]) if (!--indegree.at(next)) ready.push_back(next);
    }
    if (visited!=reachable.size()) return false;
    State invariant=state;
    invariant.integer_expression_values.clear();
    invariant.integer_expression_correlation_disabled=true;
    Value widened;widened.type=rank_load->type;widened.range={base.low,bound.low};
    widened=invariant.remember(std::move(widened));
    invariant.regions.at(rank).cells.at(0).value=widened;
    Frame iteration=frame;
    for (auto id:defs) iteration.values.erase(id);
    for (auto block:reachable) {iteration.visits.erase(block);iteration.exact_loop_rank.erase(block);}
    ProgressProbe probe{header};
    std::vector<Outcome> outcomes;
    const bool saved_points=record_points;record_points=false;
    ++progress_probe_depth;
    const Id saved_floor=progress_scalar_floor;
    // This actual replay is called from the one block-dispatch speculation guard.
    // Any nested inductive summary adds another guard depth and must not
    // create these witnesses. An already-speculative outer replay is excluded.
    const Id witness_floor=independent_object_inference_probe_depth==1 && !std::getenv("CRUCIBLE_DISABLE_PROGRESS_SCALAR_RELATION") &&
        !projection_ambiguous_observer && !invariant.native_unknown_global_observer && !invariant.native_abort_observer
        ?invariant.next_id:Id{};
    progress_scalar_floor=witness_floor;
    struct Restore {
        bool& points;bool saved;usize& depth;Id& floor;Id prior_floor;
        ~Restore(){points=saved;--depth;floor=prior_floor;}
    } restore{record_points,saved_points,progress_probe_depth,progress_scalar_floor,saved_floor};
    try {
        guard_native_stack(fn.span);
        outcomes=execute(fn,invariant,iteration,header,0,&probe);
    } catch (const Failure& failure) {
        if (tracing) std::fprintf(stderr,"PROOF_PROGRESS_TRACE checked_failure=%s\n",failure.error.message().c_str());
        return decline(__LINE__);
    }
    if (probe.backedges.empty() || outcomes.empty()) return decline(__LINE__);
    const auto includes=[](const auto& after,const auto& before) {
        return std::includes(after.begin(),after.end(),before.begin(),before.end());
    };
    const auto preserves_map=[](const auto& before,const auto& after) {
        for (const auto& [key,old]:before) {
            const auto found=after.find(key);if (found==after.end() || found->second!=old) return false;
        }
        return true;
    };
    const auto opaque_observation=[](const Region& region) {
        // A newly observed, non-owning OS handle is not backing storage or an
        // outstanding ownership debt. The stable frame/storage checks below
        // forbid its identity from escaping the iteration. No arbitrary live
        // External pointer, native allocation or borrowed byte graph qualifies.
        return region.kind==RegionKind::External && region.family=="native_borrowed_handle" &&
            region.alive==Liveness::Live && region.nullness==Nullness::NonNull && !region.owner_frame &&
            !region.storage_frame && region.read_only && !region.readable && region.extent==Interval::constant(0) &&
            !region.parent && !region.backing && !region.occupant && !region.placement_object && !region.declared_bytes &&
            !region.has_objects() && region.fields.empty() && region.cells.empty() && region.symbolic_cells.empty() &&
            region.initialized_ranges.empty() && !region.native_module_lease && !region.borrowed_value &&
            region.possible_releases.empty();
    };
    for (const auto& leaf:probe.backedges) {
        const auto& after=leaf.state;
        // Incoming exact domains are deliberately absent. Any new relation
        // or finite domain is existential iteration-local evidence; it must
        // not survive through a changing memory or foreign-observable root.
        // Persistent regions, old symbol definitions and stable frame values
        // are checked below against the original invariant, not their hulls.
        const bool fresh_witnesses=!after.integer_disjunctions.empty() || !after.unary_scalar_relations.empty();
        if (fresh_witnesses) {
            if (!witness_floor || projection_ambiguous_observer ||
                std::any_of(after.integer_disjunctions.begin(),after.integer_disjunctions.end(),[&](const auto& entry) {
                    return entry.first<witness_floor;
                }) || std::any_of(after.unary_scalar_relations.begin(),after.unary_scalar_relations.end(),[&](const auto& entry) {
                    return entry.first<witness_floor || entry.second.input<witness_floor;
                })) return decline(__LINE__);
            for (auto at=after.regions.lower_bound(witness_floor);at!=after.regions.end();++at) {
                const auto& region=at->second;
                if (region.native_exposed || region.native_global_publication || region.native_global_publication_blocked ||
                    projection_exposed_regions.contains(at->first)) return decline(__LINE__);
            }
        }
        if (after.has_children() || after.child_first_id || after.child_context || after.current_thread_identity ||
            !after.native_thread_observations.empty() || after.child_entry || !after.child_graph_roots.empty() ||
            !after.child_graph_regions.empty() || !after.child_shared_mutex_regions.empty() ||
            after.child_reads!=invariant.child_reads || after.child_writes!=invariant.child_writes ||
            after.child_atomic_reads!=invariant.child_atomic_reads || after.child_atomic_writes!=invariant.child_atomic_writes ||
            !after.mutexes.empty() || !after.protected_by.empty() || !after.held_mutexes.empty() ||
            !after.pending_mutex_acquires.empty() || !after.lock_order.empty() || !after.borrowed_native_regions.empty() ||
            !after.native_scalar_resources.empty() || !after.abstract_fields.empty() || !after.abstract_distinct.empty() ||
            !after.pending_relinquish.empty() || !after.native_window_classes.empty() || after.native_window_class_effect ||
            !after.native_window_class_encodings.empty() || !after.inferred_byte_effects.empty() ||
            !after.inferred_independent_object_ends.empty() || after.infer_requirements || after.infer_independent_object_end ||
            after.running_program!=invariant.running_program || after.normal_termination!=invariant.normal_termination ||
            after.independent_library_globals!=invariant.independent_library_globals ||
            after.quantified_read_ok!=invariant.quantified_read_ok || after.loop_read_bounds!=invariant.loop_read_bounds ||
            after.global_slots!=invariant.global_slots || after.global_cleanup.size()!=invariant.global_cleanup.size() ||
            after.native_unknown_global_observer!=invariant.native_unknown_global_observer ||
            after.compact_array_unknown_observer!=invariant.compact_array_unknown_observer ||
            after.native_abort_observer!=invariant.native_abort_observer ||
            after.parameter_symbols!=invariant.parameter_symbols || after.parameter_member_symbols!=invariant.parameter_member_symbols ||
            after.requirements!=invariant.requirements || after.requirement_origins.size()!=invariant.requirement_origins.size() ||
            !includes(after.disjoint,invariant.disjoint) || !includes(after.less_equal,invariant.less_equal) ||
            !includes(after.strict_less,invariant.strict_less) ||
            !preserves_map(invariant.pointer_offsets,after.pointer_offsets) || !leaf.frame.harness_snapshots.empty())
            return decline(__LINE__);
        for (usize i=0;i<invariant.global_cleanup.size();++i) {
            const auto& x=invariant.global_cleanup[i];const auto& y=after.global_cleanup[i];
            if (x.slot!=y.slot || x.function!=y.function || x.span!=y.span) return decline(__LINE__);
        }
        for (const auto& [id,before]:invariant.symbols) {
            const auto found=after.symbols.find(id);
            if (found==after.symbols.end()) return decline(__LINE__);
            if (before==found->second) continue;
            const auto k=builtin(before.type);
            if (before.type.pointer_depth || before.type.reference_access || !integer_width(k,program.target_layout.pointer_size))
                return decline(__LINE__);
            // Branch assumptions may narrow the same immutable scalar SSA
            // identity. Never substitute another value or change its origin.
            auto restored=found->second;
            restored.range=before.range;restored.wide_range=before.wide_range;restored.integer_bits=before.integer_bits;
            if (restored!=before) return decline(__LINE__);
            const auto original=mathematical_range(invariant,before,k,program.target_layout.pointer_size);
            const auto current=mathematical_range(after,found->second,k,program.target_layout.pointer_size);
            if (current.low.slt(original.low) || current.high.sgt(original.high)) return decline(__LINE__);
        }
        for (const auto& [id,interval]:invariant.intervals) {
            const auto found=after.intervals.find(id);
            if (found==after.intervals.end() || (interval.low_known && (!found->second.low_known || found->second.low<interval.low)) ||
                (interval.high_known && (!found->second.high_known || found->second.high>interval.high))) return decline(__LINE__);
        }
        for (const auto& [id,region]:invariant.regions) {
            const auto found=after.regions.find(id);if (found==after.regions.end()) return decline(__LINE__);
            if (id!=rank) {if (region!=found->second) return decline(__LINE__);continue;}
            auto restored=found->second;
            if (!restored.cells.contains(0)) return decline(__LINE__);
            const auto actual_rank=restored.cells.at(0).value;
            if (fresh_witnesses) {
                // Rank is the only changing persistent cell. Do not consume
                // a fresh categorical relation as an implicit loop-carried
                // fact, including through an arithmetic/cast origin chain.
                std::vector<Id> pending{actual_rank.symbol};std::set<Id> seen;
                while (!pending.empty()) {
                    const auto identity=pending.back();pending.pop_back();
                    if (identity<witness_floor || !seen.insert(identity).second) continue;
                    if (after.integer_disjunctions.contains(identity) || after.scalar_relation_mentions(identity)) return decline(__LINE__);
                    if (const auto value=after.symbols.find(identity);value!=after.symbols.end()) {
                        if (value->second.numeric_origin) {
                            pending.push_back(value->second.numeric_origin->left);pending.push_back(value->second.numeric_origin->right);
                        }
                        if (value->second.condition) {
                            pending.push_back(value->second.condition->left);pending.push_back(value->second.condition->right);
                        }
                    }
                }
            }
            restored.cells.at(0).value=widened;
            if (restored!=region) return decline(__LINE__);
            const auto previous=affine_value(after,widened),next=affine_value(after,actual_rank);
            AffineBound cap;cap.constant=bound.low;
            const auto next_range=after.interval(actual_rank);
            if (!previous || !next || !next_range.bounded() || next_range.low<base.low ||
                !affine_order(after,*previous,*next,true) || !affine_order(after,*next,cap)) return decline(__LINE__);
        }
        for (const auto& [id,region]:after.regions)
            if (!invariant.regions.contains(id) && region.alive!=Liveness::Dead && !opaque_observation(region)) return decline(__LINE__);
        // No new body SSA identity is carried. All stable designation values
        // and all persistent memory cells must be exactly unchanged above.
        if (!preserves_map(iteration.values,leaf.frame.values) || iteration.arguments!=leaf.frame.arguments) return decline(__LINE__);
    }
    // Every actual terminating path from an arbitrary invariant header was
    // checked, and every continuing path restores that invariant with a
    // strictly larger bounded offset. Include all failure alternatives and
    // their real native observations; never claim an external operation ran
    // once, succeeded, or must eventually return.
    for (auto& outcome:outcomes)
        outcome.state().effects.push_back("checked bounded progress invariant with actual provider outcomes");
    terminal_outcomes=std::move(outcomes);
    if (tracing) std::fprintf(stderr,"PROOF_PROGRESS_TRACE accepted header=%zu backedges=%zu outcomes=%zu\n",
        header.index(),probe.backedges.size(),terminal_outcomes.size());
    return true;
}

// Read-only address waits have no finite ranking: they may wake spuriously
// forever. Prove partial correctness over one exact integral cell, without
// inferring a wake, lock capability, or eventual return. This first slice is
// deliberately separate from finite scalar/range induction.
bool Engine::summarize_readonly_retry_loop(const Function& fn,State& state,Frame& frame,
    Function::BasicBlock::ID& block_id,std::vector<Outcome>& terminal_outcomes) {
    if (!state.integer_disjunctions.empty() || !state.unary_scalar_relations.empty()) return false;
    using Block=Function::BasicBlock::ID;
    if (retry_trace || fn.abstract_contract || recursive_functions.contains(fn.id.index()) ||
        state.has_children() || state.child_first_id || !state.mutexes.empty() ||
        !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        !state.native_scalar_resources.empty() || !state.borrowed_native_regions.empty() ||
        !state.pending_relinquish.empty() || !state.abstract_fields.empty() || !state.abstract_distinct.empty())
        return false;
    const auto header=block_id;
    const auto& test=fn.blocks.at(header.index());
    if (test.terminator.kind!=Term::Kind::ConditionalBranch ||
        std::none_of(test.instructions.begin(),test.instructions.end(),[](const auto& ins) {return ins.kind==I::Kind::Call && ins.result;}))
        return false;
    const auto chain=[&](Block start)->std::optional<std::vector<Block>> {
        std::vector<Block> result;
        std::set<usize> visited;
        while (start!=header) {
            if (!start || start.index()>=fn.blocks.size() || result.size()>=16 ||
                !visited.insert(start.index()).second) return {};
            const auto& block=fn.blocks.at(start.index());
            if (block.terminator.kind!=Term::Kind::Branch) return {};
            result.push_back(start);start=block.terminator.target;
        }
        if (result.empty()) return {};
        return result;
    };
    auto body=chain(test.terminator.target);
    auto alternate=chain(test.terminator.alternate_target);
    if (body.has_value()==alternate.has_value()) return false;
    const bool body_if_true=body.has_value();
    if (!body) body=std::move(alternate);
    const auto exit=body_if_true?test.terminator.alternate_target:test.terminator.target;
    std::set<usize> loop_blocks{header.index()},body_blocks;
    for (auto block:*body) {loop_blocks.insert(block.index());body_blocks.insert(block.index());}
    if (!exit || loop_blocks.contains(exit.index())) return false;
    const auto in_loop=[&](Block block){return loop_blocks.contains(block.index());};

    const auto integer=[&](Type type) {
        return !type.pointer_depth && !type.reference_access && integer_width(builtin(type),program.target_layout.pointer_size);
    };
    const auto scalar_instruction=[&](const I& ins,const std::set<usize>& locals)->bool {
        switch (ins.kind) {
        case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
        case I::Kind::NullPointer:case I::Kind::SizeOf:case I::Kind::AlignOf:
            return scalar(ins.type);
        case I::Kind::Conversion:case I::Kind::Binary:
            return scalar(ins.type) && scalar(ins.operand_type);
        case I::Kind::Allocate:
            return !ins.boolean && ins.result && scalar(ins.operand_type) && ins.type.pointer_depth;
        case I::Kind::Load:
            return scalar(ins.type) && ins.arguments.size()==1;
        case I::Kind::Store:
            return scalar(ins.type) && ins.arguments.size()==2 && locals.contains(ins.arguments.front().index());
        default:return false;
        }
    };
    // Prove the entire reachable helper graph lies in this read-only slice.
    // The effect vocabulary is compiler atomic_load, the existing explicit
    // AbstractWaitAddress provider contract, and an actual abnormal abort.
    // No arbitrary scalar foreign calls or ordinary external stores qualify.
    constexpr unsigned atomic_read=1,address_wait=2,abort_effect=4;
    std::map<usize,unsigned> helper_cache;
    std::set<usize> visiting;
    const auto helper_effect=[&](auto&& self,const Function& helper)->std::optional<unsigned> {
        if (auto found=helper_cache.find(helper.id.index());found!=helper_cache.end()) return found->second;
        if (helper.function_abi==core::intrinsic_binding &&
            core::find_intrinsic(identifiers.find(helper.name))==core::Intrinsic::AtomicLoad &&
            helper.external && !helper.abstract_contract && helper.parameters.size()==2 && integer(helper.return_type))
            return atomic_read;
        if (!visiting.insert(helper.id.index()).second || helper_cache.size()+visiting.size()>32 ||
            helper.inline_imported || helper.c_variadic || helper.meta_inline || helper.program_lifetime_helper ||
            helper.blocks.empty() || !helper.lifetime_transitions.empty() ||
            helper.return_type.pointer_depth || helper.return_type.reference_access ||
            (!scalar(helper.return_type) && builtin(helper.return_type)!=K::kw_void))
            return {};
        struct Pop { std::set<usize>& set;usize id;~Pop(){set.erase(id);} } pop{visiting,helper.id.index()};
        const bool native=helper.external && helper.abstract_contract;
        if (helper.external!=helper.abstract_contract || (!native && !helper.function_abi.empty())) return {};
        if (native && helper.function_abi!="\"system\"" && helper.function_abi!="\"C\"") return {};
        for (const auto& parameter:helper.parameters)
            if (!scalar(parameter.type) || parameter.type.reference_access>2) return {};
        std::set<usize> locals;
        for (const auto& block:helper.blocks) for (const auto& ins:block.instructions)
            if (ins.kind==I::Kind::Allocate) locals.insert(ins.result.index());
        for (const auto& event:helper.lifetime_ends)
            if (event.relocation_destination || !event.address || !locals.contains(event.address.index()) || event.member_index ||
                (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope))
                return {};
        unsigned effects=0,observations=0,markers=0;
        usize instructions=0;
        for (const auto& block:helper.blocks) {
            const auto& term=block.terminator;
            if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) {
                if (!term.target || term.target.index()<=block.id.index()) return {};
                if (term.kind==Term::Kind::ConditionalBranch &&
                    (native || !term.alternate_target || term.alternate_target.index()<=block.id.index())) return {};
            } else if (term.kind!=Term::Kind::Return && (native || term.kind!=Term::Kind::Terminate)) return {};
            for (const auto& ins:block.instructions) {
                if (++instructions>256) return {};
                if (ins.kind!=I::Kind::Call) {
                    if (!scalar_instruction(ins,locals)) return {};
                    continue;
                }
                const auto* nested=program.find(ins.callee);
                if (!nested) return {};
                if (native) {
                    if (nested->id==helper.id) {
                        if (++observations!=1) return {};
                        continue;
                    }
                    if (nested->function_abi!=core::intrinsic_binding || !ins.boolean || ++markers!=1) return {};
                    const auto claim=core::find_intrinsic(identifiers.find(nested->name));
                    if (claim==core::Intrinsic::AbstractWaitAddress && observations==0 && helper.function_abi=="\"system\"")
                        effects=address_wait;
                    else if (claim==core::Intrinsic::AbstractObserveTermination && observations==1)
                        effects=abort_effect;
                    else return {};
                } else {
                    auto nested_effect=self(self,*nested);
                    if (!nested_effect) return {};
                    effects|=*nested_effect;
                }
            }
        }
        if (native && (observations!=1 || markers!=1 || (effects!=address_wait && effects!=abort_effect))) return {};
        helper_cache.emplace(helper.id.index(),effects);
        return effects;
    };

    std::set<usize> loop_defs,body_defs,temporaries;
    std::map<usize,const I*> definitions;
    for (const auto& block:fn.blocks) if (in_loop(block.id)) for (const auto& ins:block.instructions) {
        if (ins.result) {
            loop_defs.insert(ins.result.index());definitions.emplace(ins.result.index(),&ins);
            if (body_blocks.contains(block.id.index())) body_defs.insert(ins.result.index());
        }
        if (ins.kind==I::Kind::Allocate) temporaries.insert(ins.result.index());
    }
    const auto body_value=[&](intermediate::Value::ID value){return value && body_defs.contains(value.index());};
    for (const auto& block:fn.blocks) if (!in_loop(block.id)) {
        const auto& term=block.terminator;
        if ((term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) &&
            term.target && body_blocks.contains(term.target.index())) return false;
        if (term.kind==Term::Kind::ConditionalBranch && term.alternate_target &&
            body_blocks.contains(term.alternate_target.index())) return false;
        if (body_value(term.value) || body_value(term.condition)) return false;
        for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (body_value(arg)) return false;
    }
    for (const auto& event:fn.lifetime_transitions)
        if (in_loop(event.block) || body_value(event.address) || body_value(event.count)) return false;
    for (const auto& event:fn.lifetime_ends) {
        if (!in_loop(event.block)) {
            if (body_value(event.address) || body_value(event.relocation_destination)) return false;
            continue;
        }
        if (event.relocation_destination || !event.address || !temporaries.contains(event.address.index()) || event.member_index ||
            (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope))
            return false;
    }
    const I* load_call=nullptr;
    const I* wait_call=nullptr;
    usize instructions=0;
    for (const auto& block:fn.blocks) if (in_loop(block.id)) for (const auto& ins:block.instructions) {
        if (++instructions>128) return false;
        if (ins.kind!=I::Kind::Call) {
            if (!scalar_instruction(ins,temporaries)) return false;
            continue;
        }
        const auto* target=program.find(ins.callee);
        if (!target || target->parameters.empty() || ins.arguments.empty()) return false;
        const auto effect=helper_effect(helper_effect,*target);
        if (!effect) return false;
        if (block.id==header && !load_call && *effect==atomic_read && ins.result && integer(ins.type)) load_call=&ins;
        else if (block.id!=header && !wait_call && (*effect==address_wait || *effect==(address_wait|abort_effect)) &&
            !ins.result && builtin(ins.type)==K::kw_void) wait_call=&ins;
        else return false;
    }
    if (!load_call || !wait_call || !test.terminator.condition) return false;
    const auto condition=definitions.find(test.terminator.condition.index());
    if (condition==definitions.end() || condition->second->kind!=I::Kind::Binary ||
        (condition->second->operation!=K::punc_equalequal && condition->second->operation!=K::punc_exclamationequal) ||
        (condition->second->operation==K::punc_equalequal)!=body_if_true ||
        std::none_of(condition->second->arguments.begin(),condition->second->arguments.end(),
            [&](auto arg){return arg==load_call->result;})) return false;

    const auto exact_id=[](const Address& address)->Id {
        return address.kind==AddressKind::Region && !address.sum_member && !address.offset_symbol &&
            address.offset.exact() && address.offset.low==0 ? address.region : 0;
    };
    // Only straightforward scalar frames are admitted. A wider alias or
    // ownership graph requires a separate region preservation proof.
    const auto simple=[&](const Region& region) {
        return (region.kind==RegionKind::Stack || region.kind==RegionKind::Parameter) &&
            region.alive==Liveness::Live && scalar(region.object_type) && !region.parent && !region.backing &&
            !region.placement_object && !region.occupant && !region.storage_ended && !region.declared_bytes &&
            !region.discarded_range && !region.has_objects() && region.fields.empty() && region.object_regions.empty() &&
            region.ended_objects.empty() && region.scalar_lifetimes.empty() && region.retired_prefixes.empty() &&
            !region.retired_typed_prefix && !region.class_range_known && !region.terminated_string &&
            !region.borrowed_value && !region.foreign_consumed && !region.initialization_forgotten &&
            !region.failure_storage && !region.quantified_read_origin && !region.quantified_index &&
            !region.extent_symbol && !region.alignment_symbol && !region.literal_first_nul &&
            region.possible_releases.empty() && region.symbolic_cells.empty() && region.initialized_ranges.empty() &&
            region.cells.size()<=1;
    };
    for (auto temporary:temporaries) {
        auto old=frame.values.find(temporary);
        if (old!=frame.values.end()) {
            const auto id=exact_id(old->second.address);
            if (!id || !state.regions.contains(id) || state.regions.at(id).alive!=Liveness::Dead ||
                !state.regions.at(id).storage_ended) return false;
        }
    }

    auto clear_loop_values=[&](Frame& values) {
        for (auto id:loop_defs) values.values.erase(id);
    };
    const auto ends=[&](const Function::BasicBlock& block,usize index,State& current,Frame& values)->bool {
        for (const auto& event:fn.lifetime_ends) if (event.block==block.id && event.before_instruction==index) {
            if (event.kind==Function::LifetimeEnd::Kind::ConditionalScope && !values.values.contains(event.address.index())) continue;
            const auto id=exact_id(lookup(values,event.address).address);
            if (!id || !current.regions.contains(id)) return false;
            auto& region=current.regions.at(id);
            if (event.kind==Function::LifetimeEnd::Kind::ConditionalScope && region.alive==Liveness::Dead && region.storage_ended)
                continue;
            if (!simple(region) || region.kind!=RegionKind::Stack || region.owner_frame!=frame.id ||
                region.storage_frame!=frame.id || current.pending_relinquish.contains(id)) return false;
            region.storage_ended=true;end_stack(current,id,event.span);
        }
        return true;
    };
    const auto ready_context=[&](const State& current) {
        return !current.has_children() && !current.child_first_id && current.mutexes.empty() &&
            current.held_mutexes.empty() && current.pending_mutex_acquires.empty() &&
            current.borrowed_native_regions.empty() && current.native_scalar_resources.empty() &&
            current.pending_relinquish.empty() && current.abstract_fields.empty() && current.abstract_distinct.empty();
    };
    const auto old_points=record_points;
    record_points=false;
    struct RestorePoints { bool& current;bool old;~RestorePoints(){current=old;} } restore{record_points,old_points};
    try {
        // Discover the actual first reference argument without preserving
        // any speculative pre-load values. Replay the header from the
        // widened invariant, then trace the actual compiler atomic load.
        auto probe=state;
        auto probe_frame=frame;
        clear_loop_values(probe_frame);
        for (usize index=0;index<test.instructions.size();++index) {
            if (!ends(test,index,probe,probe_frame)) return false;
            const auto& ins=test.instructions[index];
            if (&ins==load_call) break;
            budget(fn.span);instruction(fn,ins,probe,probe_frame);
        }
        const auto* loader=program.find(load_call->callee);
        auto type=loader->parameters.front().type;type.remove_pointers();type.reference_access=0;
        if (!integer(type)) return false;
        const auto pointer=resolve_designation(probe,lookup(probe_frame,load_call->arguments.front()),type);
        const auto target=exact_id(pointer.address);
        if (!target || !state.regions.contains(target)) return false;
        const auto& target_region=state.regions.at(target);
        const auto width=size(type),alignment=proved_alignment(state,target_region),native_align=native_alignment(type);
        if (!simple(target_region) || target_region.nullness!=Nullness::NonNull || !target_region.readable ||
            !same_object_type(target_region.object_type,type) || !width || (*width!=1 && *width!=2 && *width!=4 && *width!=8) ||
            !alignment || !native_align || *alignment<*native_align || *alignment<*width ||
            (native_borrows_available && !target_region.native_exposed) || target_region.cells.size()!=1 || !target_region.cells.contains(0) ||
            !same_object_type(target_region.cells.at(0).type,type)) return false;
        for (const auto& [id,region]:state.regions) if (region.alive!=Liveness::Dead) {
            if (!simple(region)) return false;
            if (id!=target && region.kind==RegionKind::Parameter &&
                !state.disjoint.contains(pair(id,target))) return false;
        }

        auto invariant=state;
        invariant.integer_expression_values.clear();
        invariant.integer_expression_correlation_disabled=true;
        Value unknown;unknown.type=type;unknown.range=numeric_type_range(type);
        invariant.regions.at(target).cells.at(0).value=invariant.remember(std::move(unknown));
        auto induction=invariant;
        auto iteration=frame;
        clear_loop_values(iteration);
        std::vector<Outcome> speculative_terminations;
        const auto run_block=[&](const Function::BasicBlock& block,State& current,Frame& values)->bool {
            for (usize index=0;index<=block.instructions.size();++index) {
                budget(fn.span);
                if (!ends(block,index,current,values)) return false;
                if (index==block.instructions.size()) break;
                const auto& ins=block.instructions[index];
                if (ins.kind!=I::Kind::Call) {instruction(fn,ins,current,values);continue;}
                const auto* callee=program.find(ins.callee);
                std::vector<Value> args;
                for (auto arg:ins.arguments) args.push_back(lookup(values,arg));
                RetryTrace trace;
                std::vector<Outcome> outcomes;
                {
                    if (retry_trace) return false;
                    retry_trace=&trace;
                    struct Reset { RetryTrace*& slot;~Reset(){slot=nullptr;} } reset{retry_trace};
                    outcomes=call(*callee,std::move(current),args,frame.id,ins.span);
                }
                if (&ins==load_call) {
                    if (trace.loads!=std::vector<Id>{target} || !trace.waits.empty()) return false;
                } else if (&ins==wait_call) {
                    if (!trace.loads.empty() || trace.waits!=std::vector<Id>{target}) return false;
                } else return false;
                std::optional<Outcome> normal;
                for (auto& outcome:outcomes) {
                    if (outcome.terminated) {
                        if (&ins!=wait_call || outcome.state().normal_termination) return false;
                        speculative_terminations.push_back(std::move(outcome));
                    } else {
                        if (normal || !ready_context(outcome.state())) return false;
                        normal=std::move(outcome);
                    }
                }
                if (!normal) return false;
                current=std::move(normal->state());assign(values,ins.result,std::move(normal->result));
            }
            return true;
        };
        if (!run_block(test,induction,iteration)) return false;
        const auto observed_condition=lookup(iteration,test.terminator.condition);
        auto exiting=induction;
        auto exit_frame=iteration;
        // The normal continuation must be reachable through the actual
        // header comparison of a fresh atomic load. A native wake NEVER
        // establishes changed value or an acquisition permission.
        if (!assume(exiting,observed_condition,!body_if_true,test.terminator.span) ||
            !assume(induction,observed_condition,body_if_true,test.terminator.span)) return false;
        for (auto block:*body) if (!run_block(fn.blocks.at(block.index()),induction,iteration)) return false;
        if (!ready_context(induction)) return false;

        const auto value_preserved=[&](const Value& before,const Value& after)->bool {
            const auto a=preservation_value(invariant,before),b=preservation_value(induction,after);
            if (!a || !b || *a!=*b) return false;
            if (integer(before.type)) {
                const auto k=builtin(before.type);
                const auto x=mathematical_range(invariant,before,k,program.target_layout.pointer_size);
                const auto y=mathematical_range(induction,after,k,program.target_layout.pointer_size);
                if (y.low.slt(x.low) || y.high.sgt(x.high)) return false;
            }
            return true;
        };
        for (const auto& [id,before]:invariant.regions) {
            const auto found=induction.regions.find(id);
            if (found==induction.regions.end()) return false;
            const auto& after=found->second;
            if (after.alive!=before.alive) return false;
            if (before.alive==Liveness::Dead) continue;
            if (!simple(after) || before.kind!=after.kind || before.nullness!=after.nullness ||
                before.owner_frame!=after.owner_frame || before.storage_frame!=after.storage_frame ||
                before.extent!=after.extent || before.extent_symbol!=after.extent_symbol ||
                before.alignment!=after.alignment || before.alignment_symbol!=after.alignment_symbol ||
                before.alignment_by_extent!=after.alignment_by_extent || before.object_type!=after.object_type ||
                before.parameter!=after.parameter || before.parameter_path!=after.parameter_path ||
                before.parameter_typed_lifetime!=after.parameter_typed_lifetime ||
                before.read_only!=after.read_only || before.readable!=after.readable ||
                before.initialized_all!=after.initialized_all || before.native_exposed!=after.native_exposed || before.native_global_publication!=after.native_global_publication ||
                        before.native_global_publication_blocked!=after.native_global_publication_blocked || before.compact_array_blocked!=after.compact_array_blocked ||
                before.all_ones_address!=after.all_ones_address || before.family!=after.family ||
                before.native_synchronous!=after.native_synchronous || before.native_inheritable!=after.native_inheritable || before.native_thread_dpi_context!=after.native_thread_dpi_context || before.native_entry_argv_count!=after.native_entry_argv_count || before.native_entry_string_source!=after.native_entry_string_source || before.native_entry_argv_invalidated!=after.native_entry_argv_invalidated ||
                before.requires_explicit_backing!=after.requires_explicit_backing || before.cells.size()!=after.cells.size())
                return false;
            for (const auto& [offset,cell]:before.cells) {
                const auto at=after.cells.find(offset);
                if (at==after.cells.end() || at->second.type!=cell.type || !value_preserved(cell.value,at->second.value)) return false;
            }
        }
        for (const auto& [id,region]:induction.regions)
            if (!invariant.regions.contains(id) && (region.alive!=Liveness::Dead || !region.storage_ended)) return false;
        for (const auto& [id,value]:frame.values)
            if (!loop_defs.contains(id) && !value_preserved(value,value)) return false;
        if (invariant.global_slots!=induction.global_slots || invariant.native_unknown_global_observer!=induction.native_unknown_global_observer || invariant.compact_array_unknown_observer!=induction.compact_array_unknown_observer || invariant.native_abort_observer!=induction.native_abort_observer ||
            invariant.global_cleanup.size()!=induction.global_cleanup.size() ||
            invariant.inferred_byte_effects.size()!=induction.inferred_byte_effects.size() ||
            !std::includes(induction.disjoint.begin(),induction.disjoint.end(),invariant.disjoint.begin(),invariant.disjoint.end()) ||
            !std::includes(induction.less_equal.begin(),induction.less_equal.end(),invariant.less_equal.begin(),invariant.less_equal.end()) ||
            !std::includes(induction.strict_less.begin(),induction.strict_less.end(),invariant.strict_less.begin(),invariant.strict_less.end()))
            return false;
        // Check all finite paths through the widened iteration. Keep any
        // checked abnormal-abort leaves, and propagate caller requirements
        // from the retry path even when normal termination is impossible.
        for (const auto& requirement:induction.requirements) exiting.require(requirement);
        for (const auto& requirement:induction.requirement_origins) exiting.require(requirement.message,requirement.span);
        for (const auto& outcome:speculative_terminations) {
            for (const auto& requirement:outcome.state().requirements) exiting.require(requirement);
            for (const auto& requirement:outcome.state().requirement_origins) exiting.require(requirement.message,requirement.span);
        }
        for (auto& outcome:speculative_terminations) {
            for (const auto& requirement:exiting.requirements) outcome.state().require(requirement);
            for (const auto& requirement:exiting.requirement_origins) outcome.state().require(requirement.message,requirement.span);
        }
        // The exit comparison constrains the actual observed load, not a
        // later independent atomic observation of this address. Keep the
        // header SSA result and loosen only the stored value identity.
        Value subsequent;subsequent.type=type;subsequent.range=numeric_type_range(type);
        exiting.regions.at(target).cells.at(0).value=exiting.remember(std::move(subsequent));
        exiting.quantified_read_ok &= induction.quantified_read_ok;
        exiting.effects.push_back("verified read-only address retry invariant; no termination or mutex acquisition guarantee");
        for (auto id:body_defs) exit_frame.values.erase(id);
        state=std::move(exiting);frame=std::move(exit_frame);block_id=exit;
        terminal_outcomes=std::move(speculative_terminations);
        return true;
    } catch (const Failure&) {return false;}
}

// Prove a finite, single-entry loop by induction when explicit exploration
// is exhausted. Carried cells are still integers; read-only accesses to
// external storage use the ordinary lifetime, extent and initialization
// checks on the widened iteration. A freshly owned fully initialized scalar
// scratch prefix may lose value facts, but every actual write is checked.
// Other caller/foreign writes, lifetime changes and converging
// internal branches are not summarized.
// An early exit is kept as a separate outcome, not merged into the backedge.
// Ordinary native code is untouched. Only an explicit proof-only nonalertable
// sleep claim can admit its checked single native observation into induction.
bool Engine::summarize_scalar_loop(const Function& fn,State& state,Frame& frame,Function::BasicBlock::ID& block_id,std::vector<LoopExit>& side_exits,bool early,bool recursive_arithmetic,bool allow_uniform_fill,bool* attempted_fill,bool equality_scan) {
    if (!state.integer_disjunctions.empty() || !state.unary_scalar_relations.empty()) return false;
    if (attempted_fill) *attempted_fill=false;
    if (receiver_trace || !state.abstract_fields.empty() || !state.abstract_distinct.empty()) return false;
    using Block=Function::BasicBlock::ID;
    if (state.has_children() || state.child_first_id || !state.mutexes.empty()) return false;
    const auto header=block_id;
    // Opt-in diagnostic only: a function-name filter allows one focused
    // reproduction to report why its mathematical induction was inadmissible.
    const auto* prefix_trace_filter=std::getenv("CRUCIBLE_PROOF_PREFIX_TRACE");
    const auto prefix_trace_name=identifiers.find(fn.name);
    const bool prefix_trace=prefix_trace_filter && *prefix_trace_filter &&
        prefix_trace_name.find(prefix_trace_filter)!=std::string_view::npos;
    const auto prefix_note=[&](const char* slice,int line) {
        if (prefix_trace) std::fprintf(stderr,
            "PROOF_PREFIX_TRACE function=%.*s header=%zu slice=%s line=%d\n",
            static_cast<int>(prefix_trace_name.size()),prefix_trace_name.data(),header.index(),slice,line);
    };

    const auto& test=fn.blocks.at(header.index());
    if (test.terminator.kind!=Term::Kind::ConditionalBranch) return false;
    // Classify edges by whether they can eventually reach the header. The
    // inductive slice accepts a single continuing chain, optionally with
    // side exits. A branch whose two successors can both return is not yet
    // a supported induction (no arbitrary join or nested-loop assumption).
    std::map<usize,std::vector<Block>> predecessors;
    for (const auto& block:fn.blocks) {
        const auto& term=block.terminator;
        if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch)
            predecessors[term.target.index()].push_back(block.id);
        if (term.kind==Term::Kind::ConditionalBranch)
            predecessors[term.alternate_target.index()].push_back(block.id);
    }
    // Only form a natural loop: returning paths must be dominated by
    // this header. In a nested loop, an exit may reach this header again
    // through the next outer iteration; that does not make it an inner
    // backedge. Reachability with the header removed identifies precisely
    // the blocks which it does not dominate.
    std::set<usize> bypasses_header;
    std::vector<Block> search{fn.blocks.front().id};
    while (!search.empty()) {
        const auto block=search.back();search.pop_back();
        if (!block || block==header || block.index()>=fn.blocks.size() || !bypasses_header.insert(block.index()).second) continue;
        const auto& term=fn.blocks.at(block.index()).terminator;
        if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) search.push_back(term.target);
        if (term.kind==Term::Kind::ConditionalBranch) search.push_back(term.alternate_target);
    }
    std::set<usize> reaches_header{header.index()};
    search={header};
    while (!search.empty()) {
        const auto block=search.back();search.pop_back();
        for (auto pred:predecessors[block.index()])
            if (!bypasses_header.contains(pred.index()) && reaches_header.insert(pred.index()).second) search.push_back(pred);
    }
    const auto can_return=[&](Block block){return block && reaches_header.contains(block.index());};
    const auto linear_body=[&](Block start)->std::optional<std::vector<Block>> {
        std::vector<Block> chain;
        std::set<usize> visited;
        while (start!=header) {
            if (!start || start.index()>=fn.blocks.size() || chain.size()>=32 || !visited.insert(start.index()).second)
                return {};
            const auto& term=fn.blocks.at(start.index()).terminator;
            chain.push_back(start);
            if (term.kind==Term::Kind::Branch) start=term.target;
            else if (term.kind==Term::Kind::ConditionalBranch && can_return(term.target)!=can_return(term.alternate_target))
                start=can_return(term.target)?term.target:term.alternate_target;
            else return {};
        }
        if (chain.empty()) return {};
        return chain;
    };
    auto body=linear_body(test.terminator.target);
    auto other=linear_body(test.terminator.alternate_target);
    if (body.has_value()==other.has_value()) return false;
    const bool body_if_true=body.has_value();
    if (!body) body=std::move(other);
    const auto exit=body_if_true?test.terminator.alternate_target:test.terminator.target;
    std::set<usize> body_blocks,loop_blocks{header.index()};
    for (auto block:*body) {body_blocks.insert(block.index());loop_blocks.insert(block.index());}
    if (!exit || can_return(exit) || loop_blocks.contains(exit.index())) return false;
    const auto in_loop=[&](Block block){return loop_blocks.contains(block.index());};
    // Normal header exits have no body SSA values. Side exits may carry
    // values or temporary lifetimes from the prefix they actually executed.
    std::set<usize> normal_exit_blocks;
    search={exit};
    while (!search.empty()) {
        const auto block=search.back();search.pop_back();
        if (!block || block.index()>=fn.blocks.size() || in_loop(block) || !normal_exit_blocks.insert(block.index()).second) continue;
        const auto& term=fn.blocks.at(block.index()).terminator;
        if (term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) search.push_back(term.target);
        if (term.kind==Term::Kind::ConditionalBranch) search.push_back(term.alternate_target);
    }

    const auto pointer_size=program.target_layout.pointer_size;
    const auto integer=[&](Type type){return !type.pointer_depth && !type.reference_access && integer_width(builtin(type),pointer_size);};
    std::map<usize,const I*> loop_defs;
    std::set<usize> body_defs,temporaries;
    std::map<usize,const I*> local_allocations;
    usize instructions=0;
    for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
        if (ins.kind==I::Kind::Allocate && ins.result) local_allocations.emplace(ins.result.index(),&ins);
        if (!in_loop(block.id)) continue;
        if (++instructions>1024) return false;
        if (ins.result) {
            loop_defs.emplace(ins.result.index(),&ins);
            if (body_blocks.contains(block.id.index())) body_defs.insert(ins.result.index());
        }
        if (ins.kind==I::Kind::Allocate) temporaries.insert(ins.result.index());
    }
    const auto refers_to_body=[&](intermediate::Value::ID value){return value && body_defs.contains(value.index());};
    if (!test.terminator.condition || refers_to_body(test.terminator.condition)) return false;
    // No other entry into the linear body and no SSA result from the body
    // escaping directly. Values carried between iterations are local cells,
    // not frame values that would refer to an arbitrary skipped iteration.
    for (const auto& block:fn.blocks) if (!in_loop(block.id)) {
        const auto& term=block.terminator;
        if ((term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) && body_blocks.contains(term.target.index()))
            return false;
        if (term.kind==Term::Kind::ConditionalBranch && body_blocks.contains(term.alternate_target.index())) return false;
        if (normal_exit_blocks.contains(block.id.index())) {
            if (refers_to_body(term.value) || refers_to_body(term.condition)) return false;
            for (const auto& ins:block.instructions) for (auto arg:ins.arguments) if (refers_to_body(arg)) return false;
        }
    }
    for (const auto& event:fn.lifetime_transitions)
        if (in_loop(event.block) || (normal_exit_blocks.contains(event.block.index()) &&
            (refers_to_body(event.address) || refers_to_body(event.count)))) return false;
    for (const auto& event:fn.lifetime_ends) {
        if (!in_loop(event.block)) {
            if (normal_exit_blocks.contains(event.block.index()) && (refers_to_body(event.address) || refers_to_body(event.relocation_destination))) return false;
            continue;
        }
        if (event.relocation_destination || event.block==header || !event.address || !temporaries.contains(event.address.index()) ||
            (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope))
            return false;
    }
    // A carried cell is a complete, known scalar stack object. A caller
    // reference is also safe to widen when its exact storage identity is
    // established and the loop does not change any address used to find it.
    std::set<Id> stable_address_cells;
    const auto stable_address=[&](auto&& self,intermediate::Value::ID address,usize depth)->std::optional<Value> {
        if (!address || depth>8) return {};
        auto definition=loop_defs.find(address.index());
        if (definition==loop_defs.end()) {
            auto at=frame.values.find(address.index());
            if (at==frame.values.end()) return {};
            return at->second;
        }
        // A pointer loaded from an unchanged, known stack slot is an
        // invariant designation, not an arbitrary previous-iteration SSA
        // value. Every write is classified below and checked against it.
        const auto& ins=*definition->second;
        if (ins.kind!=I::Kind::Load || !ins.type.pointer_depth || ins.arguments.size()!=1) return {};
        auto source=self(self,ins.arguments.front(),depth+1);
        if (!source || source->address.kind!=AddressKind::Region || source->address.sum_member || source->address.offset_symbol ||
            !source->address.offset.exact() || source->address.offset.low!=0) return {};
        const auto& region=state.regions.at(source->address.region);
        if (region.kind!=RegionKind::Stack || region.alive!=Liveness::Live || region.storage_ended || region.parent || region.backing ||
            region.placement_object || region.occupant || region.declared_bytes || region.discarded_range || region.has_objects() ||
            !region.fields.empty() || !region.object_regions.empty() || region.cells.size()!=1 || !region.cells.contains(0) ||
            !same_object_type(region.cells.at(0).type,ins.type) || !region.symbolic_cells.empty()) return {};
        stable_address_cells.insert(source->address.region);
        return region.cells.at(0).value;
    };
    const auto local_cell=[&](intermediate::Value::ID address,Type type)->std::optional<Id> {
        if (!address || !scalar(type)) return {};
        if (auto allocation=local_allocations.find(address.index());allocation!=local_allocations.end()) {
            if (allocation->second->boolean || !same_object_type(allocation->second->operand_type,type)) return {};
        }
        auto resolved=stable_address(stable_address,address,0);
        if (!resolved) return {};
        const auto& a=resolved->address;
        if (a.kind!=AddressKind::Region || a.sum_member || a.offset_symbol || !a.offset.exact() || a.offset.low!=0) return {};
        const auto& r=state.regions.at(a.region);
        if (r.kind!=RegionKind::Stack || r.alive!=Liveness::Live || r.storage_ended || r.read_only ||
            !r.storage_frame || r.owner_frame!=r.storage_frame || r.parent || r.backing || r.placement_object ||
            r.declared_bytes || r.discarded_range || r.occupant || r.has_objects() || !r.object_regions.empty() ||
            !r.fields.empty() || state.pending_relinquish.contains(a.region) ||
            !same_object_type(r.object_type,type) || r.cells.size()!=1 || !r.cells.contains(0) ||
            !same_object_type(r.cells.at(0).type,type) ||
            !r.symbolic_cells.empty() || !r.initialized_ranges.empty()) return {};
        return a.region;
    };

    // A concrete resource can be reached through an actual non-overlapping
    // semantic field chain, without being owned by the current call frame.
    // This is a candidate designation, not an ownership transfer: retain
    // the existing resource owner and the exact field carrying its base.
    std::map<Id,Id> field_prefix_owners;
    std::map<Id,Id> field_prefix_transit_owners;
    const auto field_owner=[&](Id target,Type element)->std::optional<Id> {
        const auto& resource=state.regions.at(target);
        std::optional<Id> result;
        for (const auto& [id,slot]:state.regions) {
            if (slot.alive!=Liveness::Live || !slot.parent || !slot.object_type.pointer_depth ||
                slot.cells.size()!=1 || !slot.cells.contains(0)) continue;
            const auto& pointer=slot.cells.at(0).value;
            if (pointer.address.kind!=AddressKind::Region || pointer.address.region!=target ||
                pointer.address.sum_member || pointer.address.offset_symbol ||
                !pointer.address.offset.exact() || pointer.address.offset.low!=0) continue;
            auto pointee=slot.object_type;pointee.remove_pointers();pointee.reference_access=0;
            if (!same_object_type(pointee,element) || slot.object_type.pointer_depth!=1 ||
                slot.read_only || slot.native_exposed || slot.storage_ended || slot.discarded_range ||
                slot.backing || slot.placement_object || slot.occupant || slot.has_objects() ||
                !slot.symbolic_cells.empty() || !slot.initialized_ranges.empty() || !slot.possible_releases.empty())
                return (prefix_note("field_owner",__LINE__),std::nullopt);
            std::set<Id> visited{id};
            auto child=id;
            for (;;) {
                const auto& member=state.regions.at(child);
                if (!member.parent) break;
                const auto parent=member.parent;
                if (!visited.insert(parent).second || visited.size()>64 || !state.regions.contains(parent)) return (prefix_note("field_owner",__LINE__),std::nullopt);
                const auto& owner=state.regions.at(parent);
                const auto* cls=program.find(owner.object_type.class_type);
                if (!record(owner.object_type) || !cls || owner.alive!=Liveness::Live ||
                    owner.nullness!=Nullness::NonNull || owner.storage_ended || owner.discarded_range ||
                    owner.kind!=member.kind || owner.owner_frame!=member.owner_frame ||
                    owner.backing || owner.placement_object || owner.occupant || owner.native_exposed ||
                    owner.has_objects() || owner.declared_bytes || !owner.cells.empty() ||
                    !owner.symbolic_cells.empty() || !owner.initialized_ranges.empty() ||
                    !owner.object_regions.empty() || !owner.possible_releases.empty())
                    return (prefix_note("field_owner",__LINE__),std::nullopt);
                usize slots=0;
                for (const auto& [index,field]:owner.fields) if (field==child) {
                    if (index>=cls->fields.size() || !same_object_type(cls->fields[index].type,member.object_type))
                        return (prefix_note("field_owner",__LINE__),std::nullopt);
                    ++slots;
                }
                if (slots!=1) return (prefix_note("field_owner",__LINE__),std::nullopt);
                child=parent;
            }
            const auto& root=state.regions.at(child);
            if (prefix_trace) std::fprintf(stderr,
                "PROOF_PREFIX_TRACE field=%zu root=%zu resource=%zu root_owner=%zu resource_owner=%zu helper=%zu\n",
                id,child,target,root.owner_frame,resource.owner_frame,frame.id);
            const bool global=root.kind==RegionKind::Global && state.running_program &&
                !state.independent_library_globals &&
                std::any_of(state.global_slots.begin(),state.global_slots.end(),[&](const auto& entry){return entry.second==child;});
            if (root.kind!=RegionKind::Stack && !global) return (prefix_note("field_owner",__LINE__),std::nullopt);
            if (resource.native_exposed &&
                (resource.native_global_publication!=child || !internal_source_global(state,child) ||
                    resource.owner_frame || resource.native_global_publication_blocked ||
                    state.native_unknown_global_observer || !state.native_thread_observations.empty() ||
                    state.child_context || !state.borrowed_native_regions.empty() ||
                    !state.native_scalar_resources.empty()))
                return (prefix_note("field_owner.native_publication",__LINE__),std::nullopt);
            if (resource.owner_frame!=frame.id && resource.owner_frame!=root.owner_frame) {
                // A constructor can still carry its actual allocation debt
                // while storing the base in its caller's semantic field and
                // invoking another helper. Do not equate the helper frame
                // or the field's containing frame with that existing owner.
                // Require a live exact owner-frame slot carrying the same
                // resource; the checked loop must preserve both designations
                // and the resource's original responsibility token.
                if (!resource.owner_frame) return (prefix_note("field_owner",__LINE__),std::nullopt);
                std::optional<Id> bearer;
                for (const auto& [candidate,region]:state.regions) {
                    if (region.kind!=RegionKind::Stack || region.alive!=Liveness::Live ||
                        region.owner_frame!=resource.owner_frame || region.storage_frame!=resource.owner_frame ||
                        region.parent || region.backing || region.storage_ended || region.native_exposed ||
                        region.discarded_range || region.has_objects() || region.occupant ||
                        region.cells.size()!=1 || !region.cells.contains(0) || !region.symbolic_cells.empty()) continue;
                    const auto& base=region.cells.at(0).value;
                    if (base.type.pointer_depth==1 && base.address.kind==AddressKind::Region &&
                        base.address.region==target && !base.address.sum_member && !base.address.offset_symbol &&
                        base.address.offset.exact() && base.address.offset.low==0) {bearer=candidate;break;}
                }
                if (!bearer) return (prefix_note("field_owner",__LINE__),std::nullopt);
                field_prefix_transit_owners.emplace(target,*bearer);
            }
            if (result) return (prefix_note("field_owner",__LINE__),std::nullopt); // no ambiguous second semantic owner field
            result=id;
        }
        // Incoming/foreign storage with an unresolved physical alias must
        // not retain conflicting representation facts across our write.
        for (const auto& [id,other]:state.regions)
            if (id!=target && other.alive!=Liveness::Dead &&
                (other.kind==RegionKind::Parameter || other.kind==RegionKind::External) &&
                (!other.cells.empty() || !other.symbolic_cells.empty() || other.has_objects() ||
                    other.initialized_all || !other.initialized_ranges.empty()) &&
                !state.disjoint.contains(pair(id,target))) return (prefix_note("field_owner",__LINE__),std::nullopt);
        if (!result) prefix_note("field_owner.no_candidate",__LINE__);
        return result;
    };

    // The exact scalar placement representation and a counted typed
    // prefix describe the same live elements when every existing object
    // is homogeneous, contiguous and initialized. Retain every original
    // scalar_lifetime generation: old aliases must continue to refer to
    // those identities, and later prefix retirement must invalidate them
    // through the existing typed-prefix transition. A compact generation
    // is installed only in the speculative induction/accepted exit.
    std::map<Id,Region::TypedPrefix> prefix_models;
    const auto explicit_prefix=[&](const Region& region,Type type)->std::optional<Region::TypedPrefix> {
        const auto stride=size(type),alignment=native_alignment(type);
        if (!stride || *stride<=0 || !alignment || *alignment<=0 ||
            region.objects.empty() || region.objects.size()>4096 ||
            region.objects.size()!=region.scalar_lifetimes.size()) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
        const auto known=proved_alignment(state,region);
        if (!known || *known<*alignment) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
        i64 elements=0;
        for (const auto& [offset,object]:region.objects) {
            const auto generation=region.scalar_lifetimes.find(offset);
            if (generation==region.scalar_lifetimes.end() || !generation->second || !same_object_type(object,type) ||
                offset<0 || offset%*stride) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
            if (region.typed_prefix) {
                // Older independent witnesses can occupy a proper subset
                // of a previously promoted prefix. They must still lie
                // within its established count and have the same type.
                const auto end=add(offset / *stride,1);
                if (!end || !affine_order(state,AffineBound{{},*end},region.typed_prefix->count)) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
            } else {
                const auto expected=affine_product(elements,*stride);
                if (!expected || offset!=*expected) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
                const auto cell=region.cells.find(offset);
                if (!region.initialized_all &&
                    (cell==region.cells.end() || !same_object_type(cell->second.type,type))) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
            }
            ++elements;
        }
        if (region.typed_prefix) return region.typed_prefix;
        const AffineBound count{{},elements};
        if (!counted_extent_fits(state,region,count,*stride)) return (prefix_note("explicit_prefix",__LINE__),std::nullopt);
        // generation zero denotes an uncommitted representation witness,
        // never a value used to validate an existing pointer.
        return Region::TypedPrefix{type,count,count,0};
    };

    // Counted stores into an already initialized scalar scratch allocation
    // need not preserve element values. They must preserve the allocation,
    // every live typed lifetime and the full initialized prefix. Accept only
    // a stable allocation-base pointer plus an indexed scalar destination.
    // No pointer-valued cells, placement, borrowed/foreign exposure or
    // independently owned element graph participates in this proof.
    const auto prefix_cell=[&](intermediate::Value::ID address,Type type)->std::optional<Id> {
        if (!address || !integer(type) || builtin(type)==K::kw_bool ||
            !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty()) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        const auto definition=loop_defs.find(address.index());
        if (definition==loop_defs.end()) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        const auto& offset=*definition->second;
        if (offset.kind!=I::Kind::PointerOffset || offset.operation==K::punc_minus || offset.arguments.size()!=2 ||
            !same_object_type(offset.operand_type,type)) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        auto base=stable_address(stable_address,offset.arguments.front(),0);
        const bool candidate_only=!base;
        if (!base) {
            // Previous concrete iteration identifies a candidate resource.
            // The widened iteration reevaluates the actual pointer-producing
            // field/read-only accessor and independently checks its target.
            const auto found=frame.values.find(offset.arguments.front().index());
            if (found==frame.values.end()) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
            base=found->second;
        }
        if (!base || base->address.kind!=AddressKind::Region || base->address.offset_symbol ||
            base->address.sum_member || !base->address.offset.exact() || base->address.offset.low!=0)
            return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        const auto id=base->address.region;
        const auto at=state.regions.find(id);
        if (at==state.regions.end()) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        const auto& region=at->second;
        if (prefix_trace) std::fprintf(stderr,
            "PROOF_PREFIX_TRACE resource=%zu owner=%zu objects=%zu scalar_lifetimes=%zu cells=%zu typed_prefix=%d declared_bytes=%d retired=%d\n",
            id,region.owner_frame,region.objects.size(),region.scalar_lifetimes.size(),region.cells.size(),
            static_cast<int>(region.typed_prefix.has_value()),static_cast<int>(region.declared_bytes),
            static_cast<int>(region.retired_typed_prefix));
        if (region.kind!=RegionKind::Resource || !frame.id || region.parameter ||
            region.family.empty() || region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull ||
            region.read_only || !region.readable ||
            (region.native_exposed && (!region.native_global_publication || region.native_global_publication_blocked)) || region.storage_ended ||
            region.borrowed_value || region.foreign_consumed || region.initialization_forgotten ||
            region.parent || region.backing || region.placement_object || region.occupant ||
            region.declared_bytes || region.discarded_range || region.retired_typed_prefix ||
            region.class_tail || region.native_opaque || region.native_module_lease ||
            !region.object_regions.empty() || !region.fields.empty() ||
            !region.ended_objects.empty() || !region.retired_prefixes.empty() ||
            !region.possible_releases.empty() || state.pending_relinquish.contains(id))
            {
                if (prefix_trace) std::fprintf(stderr,
                    "PROOF_PREFIX_TRACE resource_flags kind=%d parameter=%d family_empty=%d alive=%d nullness=%d read_only=%d readable=%d exposed=%d global_publication=%zu ended=%d forgotten=%d pending=%d\n",
                    static_cast<int>(region.kind),static_cast<int>(region.parameter.has_value()),
                    static_cast<int>(region.family.empty()),static_cast<int>(region.alive),
                    static_cast<int>(region.nullness),static_cast<int>(region.read_only),
                    static_cast<int>(region.readable),static_cast<int>(region.native_exposed),
                    static_cast<usize>(region.native_global_publication),static_cast<int>(region.storage_ended),
                    static_cast<int>(region.initialization_forgotten),static_cast<int>(state.pending_relinquish.contains(id)));
                return (prefix_note("prefix_cell",__LINE__),std::nullopt);
            }
        const bool explicit_lifetimes=!region.objects.empty() || !region.scalar_lifetimes.empty();
        auto prefix=region.typed_prefix;
        if (explicit_lifetimes) prefix=explicit_prefix(region,type);
        if (!prefix || !same_object_type(prefix->type,type) ||
            !affine_equal(state,prefix->initialized,prefix->count)) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        for (const auto& [other_id,other]:state.regions)
            if (other_id!=id && (other.parent==id || other.backing==id)) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
        if (candidate_only || region.owner_frame!=frame.id || explicit_lifetimes || region.native_exposed) {
            const auto owner=field_owner(id,type);
            if (!owner) return (prefix_note("prefix_cell",__LINE__),std::nullopt);
            field_prefix_owners.emplace(id,*owner);
        }
        prefix_models.emplace(id,*prefix);
        return id;
    };
    std::map<const I*,Id> prefix_stores;
    std::set<Id> prefix_writes;
    bool has_nonlocal_call=false;
    const I* byte_copy_store=nullptr;
    const I* byte_copy_load=nullptr;
    Id byte_copy_target{},byte_copy_source{};
    const auto raw_byte_region=[&](intermediate::Value::ID address)->std::optional<Id> {
        const auto definition=loop_defs.find(address.index());
        if (definition==loop_defs.end()) return {};
        const auto& offset=*definition->second;
        if (offset.kind!=I::Kind::PointerOffset || offset.operation==K::punc_minus ||
            offset.arguments.size()!=2 || builtin(offset.operand_type)!=K::kw_u08 ||
            offset.operand_type.pointer_depth || offset.operand_type.reference_access) return {};
        const auto base=frame.values.find(offset.arguments.front().index());
        if (base==frame.values.end()) return {};
        const auto& a=base->second.address;
        if (a.kind!=AddressKind::Region || a.sum_member || a.offset_symbol || !a.offset.exact() ||
            a.offset.low!=0 || !state.regions.contains(a.region)) return {};
        const auto& r=state.regions.at(a.region);
        if (r.kind!=RegionKind::Resource || !r.owner_frame || r.parameter || r.family.empty() ||
            r.alive!=Liveness::Live || r.nullness!=Nullness::NonNull || !r.readable ||
            !r.declared_bytes || r.storage_ended || r.native_exposed || r.borrowed_value ||
            r.foreign_consumed || r.initialization_forgotten || r.parent || r.backing ||
            r.placement_object || r.occupant || r.discarded_range || r.has_objects() ||
            !r.scalar_lifetimes.empty() || !r.ended_objects.empty() || !r.retired_prefixes.empty() ||
            r.retired_typed_prefix || r.native_opaque || r.native_module_lease ||
            !r.possible_releases.empty() || state.pending_relinquish.contains(a.region)) return {};
        return a.region;
    };
    usize nonlocal_calls=0;
    const I* receiver_call=nullptr;

    // A provider can explicitly claim that a void, nonalertable native sleep
    // of one u32 duration performs no callback dispatch and no mutation of
    // Cinnabar-observable state. Merely having scalar ABI arguments is NOT such a claim. Recognize
    // only a straight-line proof body that observes the actual native call and
    // then makes that claim; the ordinary interpreter still checks both.
    // Avoid summarizing outstanding borrowed-native regions, integral-resource
    // identities, mutexes, and transfers across even this scheduling effect.
    const auto scheduling_context=[&](const State& current) {
        return !current.has_children() && !current.child_first_id && current.mutexes.empty() &&
            current.held_mutexes.empty() && current.pending_mutex_acquires.empty() &&
            current.borrowed_native_regions.empty() && current.native_scalar_resources.empty() &&
            current.pending_relinquish.empty() && current.abstract_fields.empty() && current.abstract_distinct.empty();
    };
    const auto native_sleep_observation=[&](const Function& callee)->bool {
        if (!scheduling_context(state) || !callee.external || !callee.abstract_contract || callee.inline_imported ||
            callee.c_variadic || callee.meta_inline || callee.program_lifetime_helper || callee.blocks.empty() ||
            callee.function_abi!="\"system\"" || !callee.lifetime_transitions.empty() ||
            callee.return_type.pointer_depth || callee.return_type.reference_access ||
            builtin(callee.return_type)!=K::kw_void || callee.parameters.size()!=1) return false;
        const auto duration=callee.parameters.front().type;
        if (!integer(duration) || builtin(duration)!=K::kw_u32) return false;
        std::set<usize> locals,visited;
        for (const auto& block:callee.blocks) for (const auto& ins:block.instructions)
            if (ins.kind==I::Kind::Allocate) {
                if (ins.boolean || !ins.result || !integer(ins.operand_type) || ins.type.pointer_depth!=1) return false;
                locals.insert(ins.result.index());
            }
        for (const auto& event:callee.lifetime_ends) if (event.relocation_destination || !event.address || !locals.contains(event.address.index()) ||
            event.member_index || (event.kind!=Function::LifetimeEnd::Kind::Scope &&
            event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return false;
        bool observed=false,claimed=false;
        auto at=callee.blocks.front().id;
        while (at && at.index()<callee.blocks.size() && visited.insert(at.index()).second) {
            const auto& block=callee.blocks.at(at.index());
            for (const auto& ins:block.instructions) switch (ins.kind) {
            case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
            case I::Kind::SizeOf:case I::Kind::AlignOf:
                if (!integer(ins.type)) return false;
                break;
            case I::Kind::Load:case I::Kind::Store:
                if (!integer(ins.type) || ins.arguments.empty() || !locals.contains(ins.arguments.front().index())) return false;
                break;
            case I::Kind::Conversion:
                if (!integer(ins.type) || !integer(ins.operand_type)) return false;
                break;
            case I::Kind::Allocate:break;
            case I::Kind::Call: {
                if (ins.result || ins.type.pointer_depth || ins.type.reference_access || builtin(ins.type)!=K::kw_void)
                    return false;
                if (ins.callee==callee.id) {
                    if (observed || claimed || ins.arguments.size()!=1) return false;
                    observed=true;break;
                }
                const auto* marker=program.find(ins.callee);
                if (!observed || claimed || !marker || !marker->external || marker->abstract_contract ||
                    marker->c_variadic || !marker->parameters.empty() || !ins.boolean || !ins.arguments.empty() ||
                    marker->return_type.pointer_depth || marker->return_type.reference_access ||
                    builtin(marker->return_type)!=K::kw_void || marker->function_abi!=core::intrinsic_binding ||
                    core::find_intrinsic(identifiers.find(marker->name))!=core::Intrinsic::AbstractObserveNonalertableSleep)
                    return false;
                claimed=true;break;
            }
            default:return false;
            }
            const auto& term=block.terminator;
            if (term.kind==Term::Kind::Return)
                return !term.value && observed && claimed && visited.size()==callee.blocks.size();
            if (term.kind!=Term::Kind::Branch || !term.target || term.target.index()<=at.index()) return false;
            at=term.target;
        }
        return false;
    };

    // A branching read-only helper may be used inside an induction.
    // Prove its entire call graph has no externally observable writes or
    // escaping local storage; the helper still executes through the ordinary
    // checker. This is intentionally narrower than a general call summary.
    std::map<usize,bool> checked_read_only;
    const auto readonly_helper=[&](const Function& callee)->bool {
        if (auto found=checked_read_only.find(callee.id.index());found!=checked_read_only.end()) return found->second;
        if (!integer(callee.return_type)) return false;
        std::set<usize> visited;
        std::vector<const Function*> pending{&callee};
        const auto reject=[&]{checked_read_only.emplace(callee.id.index(),false);return false;};
        while (!pending.empty()) {
            const auto& current=*pending.back();pending.pop_back();
            if (!visited.insert(current.id.index()).second) continue;
            if (const auto* linear=linear_summary(current);linear && !linear->writes_external) continue;
            if (closed_scalar_function(current)) continue;
            if (current.external || current.inline_imported || current.native_extern || current.c_variadic ||
                current.meta_inline || !current.function_abi.empty() || current.program_lifetime_helper ||
                current.id==test_entry || primitives.contains(current.id.index()) || current.blocks.empty() ||
                !current.lifetime_transitions.empty() || !integer(current.return_type)) return reject();
            for (const auto& parameter:current.parameters)
                if (!scalar(parameter.type) || parameter.type.reference_access>1) return reject();
            std::set<usize> locals;
            for (const auto& block:current.blocks) for (const auto& ins:block.instructions)
                if (ins.kind==I::Kind::Allocate) {
                    if (!ins.result || ins.boolean || !scalar(ins.operand_type)) return reject();
                    locals.insert(ins.result.index());
                }
            for (const auto& event:current.lifetime_ends)
                if (event.relocation_destination || !event.address || !locals.contains(event.address.index()) || event.member_index ||
                    (event.kind!=Function::LifetimeEnd::Kind::Scope && event.kind!=Function::LifetimeEnd::Kind::ConditionalScope)) return reject();
            for (const auto& block:current.blocks) {
                if (block.terminator.kind!=Term::Kind::Return && block.terminator.kind!=Term::Kind::Branch &&
                    block.terminator.kind!=Term::Kind::ConditionalBranch) return reject();
                for (const auto& ins:block.instructions) switch (ins.kind) {
                case I::Kind::Parameter:case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:
                case I::Kind::NullPointer:case I::Kind::SizeOf:case I::Kind::AlignOf:
                    if (!scalar(ins.type)) return reject();
                    break;
                case I::Kind::FieldAddress:case I::Kind::PointerOffset:
                    if (!ins.type.pointer_depth) return reject();
                    break;
                case I::Kind::Conversion:case I::Kind::Binary:
                    if (!scalar(ins.type) || !scalar(ins.operand_type)) return reject();
                    break;
                case I::Kind::Load:
                    if (!scalar(ins.type) || ins.arguments.size()!=1) return reject();
                    break;
                case I::Kind::Store:
                    if (!scalar(ins.type) || ins.arguments.size()!=2 || !locals.contains(ins.arguments.front().index()))
                        return reject();
                    break;
                case I::Kind::Allocate:break;
                case I::Kind::Call: {
                    const auto* nested=program.find(ins.callee);
                    if (!nested || !scalar(ins.type)) return reject();
                    // A mutating receiver can impose access requirements even
                    // when its implementation happens not to store a field.
                    if (std::any_of(nested->parameters.begin(),nested->parameters.end(),[](const auto& p) {
                        return p.type.reference_access>1;
                    })) return reject();
                    pending.push_back(nested);break;
                }
                default:return reject();
                }
            }
        }
        checked_read_only.emplace(callee.id.index(),true);
        return true;
    };
    struct Carried { Type type; MathRange invariant; std::vector<const I*> stores; };
    std::map<Id,Carried> carried;
    std::set<usize> seen;
    // Lowering a designated nested member may emit an unused aggregate
    // value read while deriving the actual member address. The ordinary
    // evaluator still checks every constituent load/lifetime; this neither
    // admits record stores nor allows record values as carried state or
    // arguments. Prove the aggregate SSA result has no executable consumer.
    const auto unused_record_read=[&](const I& ins) {
        if (ins.kind!=I::Kind::Load || !ins.result || ins.type.pointer_depth ||
            ins.type.reference_access || !record(ins.type)) return false;
        for (const auto& block:fn.blocks) {
            if (block.terminator.value==ins.result || block.terminator.condition==ins.result) return false;
            for (const auto& consumer:block.instructions)
                if (std::find(consumer.arguments.begin(),consumer.arguments.end(),ins.result)!=consumer.arguments.end())
                    return false;
        }
        for (const auto& event:fn.lifetime_transitions)
            if (event.address==ins.result || event.count==ins.result) return false;
        for (const auto& event:fn.lifetime_ends) if (event.address==ins.result || event.relocation_destination==ins.result) return false;
        return true;
    };
    const auto check_block=[&](const Function::BasicBlock& block,bool is_header)->bool {
        for (const auto& ins:block.instructions) {
            for (auto arg:ins.arguments)
                if (!arg || (loop_defs.contains(arg.index()) && !seen.contains(arg.index()))) return (prefix_note("check_block",__LINE__),false);
            switch (ins.kind) {
            case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:case I::Kind::NullPointer:
                if (!scalar(ins.type)) return (prefix_note("check_block",__LINE__),false);
                break;
            case I::Kind::Conversion:case I::Kind::Binary:
                if (!scalar(ins.type) || !scalar(ins.operand_type)) return (prefix_note("check_block",__LINE__),false);
                break;
            case I::Kind::FieldAddress:case I::Kind::PointerOffset:
                if (!ins.type.pointer_depth) return (prefix_note("check_block",__LINE__),false);
                break;
            case I::Kind::Allocate:
                if (is_header || !ins.result || ins.boolean || !scalar(ins.operand_type)) return (prefix_note("check_block",__LINE__),false);
                break;
            case I::Kind::Load:case I::Kind::Store: {
                const bool write=ins.kind==I::Kind::Store;
                if ((is_header && write) || (!scalar(ins.type) && !unused_record_read(ins)) ||
                    ins.arguments.size()!=(write?2:1)) {
                    if (prefix_trace) std::fprintf(stderr,
                        "PROOF_PREFIX_TRACE access=%s builtin=%d class=%zu pointers=%u reference=%u arguments=%zu header=%d result=%zu\n",
                        write?"store":"load",static_cast<int>(builtin(ins.type)),
                        ins.type.class_type?ins.type.class_type.index():0,
                        static_cast<unsigned>(ins.type.pointer_depth),static_cast<unsigned>(ins.type.reference_access),
                        ins.arguments.size(),static_cast<int>(is_header),ins.result?ins.result.index():0);
                    return (prefix_note("check_block",__LINE__),false);
                }
                const auto address=ins.arguments.front();
                if (temporaries.contains(address.index())) {
                    if (is_header || !same_object_type(local_allocations.at(address.index())->operand_type,ins.type)) return (prefix_note("check_block",__LINE__),false);
                } else if (write) {
                    // A carried stack cell retains its mathematical range.
                    // A freshly owned initialized prefix instead loses
                    // element values while keeping exact live extent.
                    auto id=local_cell(address,ins.type);
                    if (id && integer(ins.type)) {
                        auto [at,inserted]=carried.try_emplace(*id,Carried{ins.type,
                            mathematical_range(state,state.regions.at(*id).cells.at(0).value,builtin(ins.type),pointer_size),{}});
                        at->second.stores.push_back(&ins);
                    } else if (auto scratch=prefix_cell(address,ins.type)) {
                        prefix_stores.emplace(&ins,*scratch);
                        prefix_writes.insert(*scratch);
                    } else {
                        // A single actual byte load/store pair can establish
                        // a fresh destination initialized prefix, including
                        // the copy into enlarged reserved storage.
                        if (byte_copy_store || !integer(ins.type) || builtin(ins.type)!=K::kw_u08) return (prefix_note("check_block",__LINE__),false);
                        const auto source=loop_defs.find(ins.arguments.back().index());
                        if (source==loop_defs.end() || source->second->kind!=I::Kind::Load ||
                            source->second->arguments.size()!=1 || !same_object_type(source->second->type,ins.type)) return (prefix_note("check_block",__LINE__),false);
                        const auto dest=raw_byte_region(address);
                        const auto src=raw_byte_region(source->second->arguments.front());
                        if (!dest || !src || *dest==*src) return (prefix_note("check_block",__LINE__),false);
                        const auto& resource=state.regions.at(*dest);
                        if (resource.owner_frame!=frame.id || resource.read_only) return (prefix_note("check_block",__LINE__),false);
                        byte_copy_store=&ins;byte_copy_load=source->second;
                        byte_copy_target=*dest;byte_copy_source=*src;
                    }
                }
                // Loads from nonlocal addresses are checked, not assumed,
                // when the actual widened block is interpreted below.
                break;
            }
            case I::Kind::Call: {
                const auto primitive=primitives.find(ins.callee.index());
                const auto* callee=program.find(ins.callee);
                if (!callee || (builtin(ins.type)!=K::kw_void && !scalar(ins.type))) return (prefix_note("check_block",__LINE__),false);
                const bool closed=closed_scalar_function(*callee);
                const auto* linear=linear_summary(*callee);
                const bool read_only=linear && !linear->writes_external;
                const bool trusted=primitive!=primitives.end() && primitive->second.kind==Primitive::Kind::Scalar;
                // Keep the scratch write slice closed to native effects and
                // to helper-summarized calls other than proven local/read-only
                // source transitions.
                if (callee->external || (linear && linear->thread_transition) || (!closed && !read_only)) {
                    has_nonlocal_call=true;++nonlocal_calls;
                }
                if (!closed && !read_only && (is_header || (!trusted && !readonly_helper(*callee) &&
                    !native_sleep_observation(*callee)))) {
                    // A single actual ordinary receiver step can be checked
                    // against a coupled length/backing invariant below. Its
                    // potentially allocating branch is not assumed safe:
                    // the scoped execution trace must prove it unreachable.
                    if (is_header || receiver_call || callee->external || callee->native_extern ||
                        callee->abstract_contract || callee->inline_imported || !callee->function_abi.empty() ||
                        callee->program_lifetime_helper || callee->readonly_receiver ||
                        callee->parameters.empty() || ins.arguments.size()!=callee->parameters.size() ||
                        identifiers.find(callee->parameters.front().name)!="this" ||
                        callee->parameters.front().type.pointer_depth!=1 ||
                        callee->parameters.front().type.reference_access==3 ||
                        (builtin(callee->return_type)!=K::kw_bool && builtin(callee->return_type)!=K::kw_void) ||
                        std::any_of(callee->parameters.begin()+1,callee->parameters.end(),[&](const auto& parameter){
                            return !integer(parameter.type);
                        })) return (prefix_note("check_block",__LINE__),false);
                    auto receiver=callee->parameters.front().type;
                    receiver.remove_pointers();receiver.reference_access=0;
                    if (!record(receiver)) return (prefix_note("check_block",__LINE__),false);
                    receiver_call=&ins;
                }
                for (const auto& p:callee->parameters) if (!scalar(p.type)) return (prefix_note("check_block",__LINE__),false);
                break;
            }
            default:return (prefix_note("check_block",__LINE__),false);
            }
            if (ins.result) seen.insert(ins.result.index());
        }
        return true;
    };
    if (!check_block(test,true)) return (prefix_note("check_block",__LINE__),false);
    for (auto block:*body) if (!check_block(fn.blocks.at(block.index()),false)) return (prefix_note("check_block",__LINE__),false);
    if (carried.empty() || carried.size()>8) return (prefix_note("check_block",__LINE__),false);
    for (auto region:stable_address_cells) if (carried.contains(region)) return (prefix_note("check_block",__LINE__),false);
    i64 equality_entry_rank=-1;
    if (equality_scan) {
        // A small bounded comparison can otherwise fork one mismatch path per
        // byte. Admit only the source equality scan, not arbitrary read-only
        // functions or a spelling of a library function. The existing actual
        // inductive interpreter below still validates every access/exit and
        // restores the invariant on the actual continuing edge.
        const auto reject=[&](int line) { return (prefix_note("equality_shape",line),false); };
        if (!body_if_true || carried.size()!=1 || !prefix_writes.empty() || byte_copy_store || receiver_call || has_nonlocal_call ||
            !state.running_program || state.infer_requirements || state.independent_library_globals || !state.loop_read_bounds.empty() ||
            !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() || !state.pending_relinquish.empty() ||
            !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty()) return reject(__LINE__);
        const auto rank=carried.begin()->first;
        const auto& cell=carried.begin()->second;
        const auto& slot=state.regions.at(rank);
        const auto count=state.interval(slot.cells.at(0).value);
        if (slot.owner_frame!=frame.id || slot.storage_frame!=frame.id || slot.native_exposed || slot.native_global_publication_blocked ||
            builtin(cell.type)!=K::kw_usize || !count.exact() || count.low<0 || count.low>1 || cell.stores.size()!=1) return reject(__LINE__);
        const auto visit=frame.visits.find(header.index());
        if (visit==frame.visits.end() || visit->second!=static_cast<usize>(count.low+1)) return reject(__LINE__);
        equality_entry_rank=count.low;
        const bool first_header=count.low==0;
        const auto definition=[&](intermediate::Value::ID id)->const I* {
            if (!id) return nullptr;
            const auto found=loop_defs.find(id.index());
            return found==loop_defs.end()?nullptr:found->second;
        };
        const auto rank_load=[&](intermediate::Value::ID id) {
            const auto* ins=definition(id);
            return ins && ins->kind==I::Kind::Load && ins->arguments.size()==1 && same_object_type(ins->type,cell.type) &&
                local_cell(ins->arguments.front(),cell.type)==rank;
        };
        const auto* condition=definition(test.terminator.condition);
        if (!condition || condition->kind!=I::Kind::Binary || condition->operation!=K::punc_lchevron || condition->arguments.size()!=2 ||
            !same_object_type(condition->operand_type,cell.type) || !rank_load(condition->arguments.front())) return reject(__LINE__);
        const auto* increment=definition(cell.stores.front()->arguments.back());
        if (!increment || increment->kind!=I::Kind::Binary || increment->operation!=K::punc_plus || increment->arguments.size()!=2 ||
            !same_object_type(increment->type,cell.type) || !same_object_type(increment->operand_type,cell.type)) return reject(__LINE__);
        const auto one=[&](intermediate::Value::ID id) {
            const auto* ins=definition(id);
            return ins && ins->kind==I::Kind::Integer && ins->integer=="1" && same_object_type(ins->type,cell.type);
        };
        if (!((rank_load(increment->arguments[0]) && one(increment->arguments[1])) ||
              (rank_load(increment->arguments[1]) && one(increment->arguments[0])))) return reject(__LINE__);
        const I* mismatch=nullptr;
        Block mismatch_exit{};
        for (auto id:*body) {
            const auto& term=fn.blocks.at(id.index()).terminator;
            if (term.kind!=Term::Kind::ConditionalBranch) continue;
            if (mismatch) return reject(__LINE__);
            mismatch=definition(term.condition);
            if (!mismatch || mismatch->kind!=I::Kind::Binary || mismatch->arguments.size()!=2 ||
                !((mismatch->operation==K::punc_exclamationequal && !can_return(term.target) && can_return(term.alternate_target)) ||
                  (mismatch->operation==K::punc_equalequal && can_return(term.target) && !can_return(term.alternate_target)))) return reject(__LINE__);
            mismatch_exit=can_return(term.target)?term.alternate_target:term.target;
        }
        if (!mismatch) return reject(__LINE__);
        // Only accept the literal Boolean returns of the equality scan. Its
        // actual exit blocks (including cleanup) will still execute normally.
        const auto returns_bool=[&](Block entry,bool expected) {
            // Return lowering creates the literal SSA value before ordinary
            // local destruction. A hidden destruction flag can introduce
            // an acyclic conditional cleanup edge and a join before Return.
            // Require every reachable return to use a proved Boolean literal
            // dominating it, not just one possible cleanup route. These
            // instructions still execute in the ordinary exit interpreter.
            if (!entry || entry.index()>=fn.blocks.size() || in_loop(entry)) return false;
            std::set<usize> nodes{entry.index()};
            std::vector<Block> pending{entry};
            std::map<usize,std::vector<usize>> edges;
            std::map<usize,usize> indegree;
            for (usize index=0;index<pending.size();++index) {
                if (nodes.size()>32) return false;
                const auto current=pending[index];
                const auto& term=fn.blocks.at(current.index()).terminator;
                const auto edge=[&](Block next) {
                    if (!next || next.index()>=fn.blocks.size() || in_loop(next)) return false;
                    edges[current.index()].push_back(next.index());++indegree[next.index()];
                    if (nodes.insert(next.index()).second) pending.push_back(next);
                    return true;
                };
                if (term.kind==Term::Kind::Return) continue;
                if (term.kind!=Term::Kind::Branch && term.kind!=Term::Kind::ConditionalBranch) return false;
                if (!edge(term.target) || (term.kind==Term::Kind::ConditionalBranch && !edge(term.alternate_target))) return false;
            }
            if (indegree[entry.index()]) return false;
            std::vector<usize> ready{entry.index()};
            std::map<usize,std::set<usize>> dominating_constants;
            dominating_constants.emplace(entry.index(),std::set<usize>{});
            usize processed=0,returns=0;
            while (!ready.empty()) {
                const auto current=ready.back();ready.pop_back();++processed;
                auto& constants=dominating_constants.at(current);
                const auto& block=fn.blocks.at(current);
                for (const auto& ins:block.instructions)
                    if (ins.kind==I::Kind::Boolean && ins.result && ins.boolean==expected && builtin(ins.type)==K::kw_bool && !ins.type.pointer_depth)
                        constants.insert(ins.result.index());
                const auto& term=block.terminator;
                if (term.kind==Term::Kind::Return) {
                    if (!term.value || !constants.contains(term.value.index())) return false;
                    ++returns;
                }
                for (auto next:edges[current]) {
                    auto [at,inserted]=dominating_constants.try_emplace(next,constants);
                    if (!inserted) std::erase_if(at->second,[&](usize value) {return !constants.contains(value);});
                    if (!--indegree.at(next)) ready.push_back(next);
                }
            }
            return processed==nodes.size() && returns;
        };
        if (!returns_bool(mismatch_exit,false) || !returns_bool(exit,true)) return reject(__LINE__);
        // Prove the two input bases and comparison bound do not depend on the
        // carried rank. They may be ordinary read-only member designations.
        const auto stable_input=[&](auto&& self,intermediate::Value::ID id,usize depth)->bool {
            if (!id || depth>8 || rank_load(id)) return false;
            const auto* ins=definition(id);
            if (!ins) return frame.values.contains(id.index());
            if (ins->kind==I::Kind::Integer || ins->kind==I::Kind::Boolean) return true;
            if (ins->arguments.size()!=1) return false;
            if (ins->kind!=I::Kind::Load && ins->kind!=I::Kind::FieldAddress &&
                !(ins->kind==I::Kind::Conversion && ins->type.pointer_depth && ins->operand_type.pointer_depth)) return false;
            return self(self,ins->arguments.front(),depth+1);
        };
        // On the first real header the invariant source base expressions have
        // not run yet. Evaluate only their checked, rank-independent source
        // dependency slice in a private copy. This only selects the same
        // existing literal/startup range candidate; neither copy is used as
        // the base of the actual widened proof below.
        std::optional<State> selection_state;
        std::optional<Frame> selection_frame;
        std::set<usize> selected,selecting;
        if (first_header) {selection_state.emplace(state);selection_frame.emplace(frame);}
        const auto rank_symbol=slot.cells.at(0).value.symbol;
        const auto select_input=[&](auto&& self,intermediate::Value::ID id,usize depth)->bool {
            if (!id || depth>8 || rank_load(id)) return false;
            const auto* ins=definition(id);
            auto& candidate=*selection_frame;
            const auto independent_value=[&](intermediate::Value::ID value) {
                const auto found=candidate.values.find(value.index());
                return found!=candidate.values.end() &&
                    (!rank_symbol || found->second.symbol!=rank_symbol) &&
                    (found->second.address.kind!=AddressKind::Region || found->second.address.region!=rank);
            };
            if (!ins) return independent_value(id);
            if (selected.contains(id.index())) return independent_value(id);
            if (!selecting.insert(id.index()).second) return false;
            const bool constant=ins->kind==I::Kind::Integer || ins->kind==I::Kind::Boolean;
            if (constant) {
                if (!ins->arguments.empty() || !integer(ins->type)) return false;
            } else {
                if (ins->arguments.size()!=1 || (ins->kind!=I::Kind::Load && ins->kind!=I::Kind::FieldAddress &&
                    !(ins->kind==I::Kind::Conversion && ins->type.pointer_depth && ins->type.pointer_depth==ins->operand_type.pointer_depth)) ||
                    !self(self,ins->arguments.front(),depth+1)) return false;
                if (ins->kind==I::Kind::Load && !independent_value(ins->arguments.front())) return false;
            }
            // No call, mutation, allocation, index access or pointer-to-bits
            // conversion is evaluated by this selection slice. The ordinary
            // instruction checker validates these actual field/slot reads.
            budget(ins->span);
            instruction(fn,*ins,*selection_state,candidate);
            selecting.erase(id.index());selected.insert(id.index());
            return independent_value(id);
        };
        const auto checked_input=[&](intermediate::Value::ID id) {
            if (!stable_input(stable_input,id,0)) return false;
            if (!first_header) return true;
            const bool saved_points=record_points;record_points=false;
            struct RestorePoints { bool& points;bool prior;~RestorePoints(){points=prior;} } restore{record_points,saved_points};
            try {
                return select_input(select_input,id,0);
            } catch (const Failure&) { return false; }
        };
        if (!checked_input(condition->arguments.back())) return reject(__LINE__);
        if (first_header) {
            const auto bound=selection_state->interval(lookup(*selection_frame,condition->arguments.back()));
            if (!bound.exact() || bound.low<2) return reject(__LINE__);
        }
        std::set<const I*> element_offsets;
        std::array<Id,2> bases{};
        for (usize index=0;index<bases.size();++index) {
            const auto* read=definition(mismatch->arguments[index]);
            if (!read || read->kind!=I::Kind::Load || read->arguments.size()!=1 || read->type.pointer_depth || read->type.reference_access ||
                (builtin(read->type)!=K::kw_char && builtin(read->type)!=K::kw_u08) || !same_object_type(read->type,mismatch->operand_type)) return reject(__LINE__);
            const auto* offset=definition(read->arguments.front());
            if (!offset || offset->kind!=I::Kind::PointerOffset || offset->operation==K::punc_minus || offset->arguments.size()!=2 ||
                !same_object_type(offset->operand_type,read->type) || !rank_load(offset->arguments.back()) ||
                !checked_input(offset->arguments.front())) return reject(__LINE__);
            element_offsets.insert(offset);
            // Actual prior-iteration or privately re-evaluated designations
            // select a candidate only. The widened iteration reevaluates both
            // source loads itself, from the original caller state.
            const auto& candidate=first_header?*selection_frame:frame;
            const auto found=candidate.values.find(offset->arguments.front().index());
            if (found==candidate.values.end()) return reject(__LINE__);
            const auto& address=found->second.address;
            if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol || !address.offset.exact() || address.offset.low!=0 ||
                address.scalar_lifetime || address.prefix_origin || !state.regions.contains(address.region)) return reject(__LINE__);
            const auto& region=state.regions.at(address.region);
            if (region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || !region.read_only || !region.readable ||
                region.storage_ended || region.discarded_range || region.initialization_forgotten || region.native_exposed || region.native_global_publication_blocked ||
                region.parent || region.backing || region.has_objects() || !region.possible_releases.empty() ||
                !same_object_type(region.object_type,read->type)) return reject(__LINE__);
            bases[index]=address.region;
        }
        const auto& lhs=state.regions.at(bases[0]);const auto& rhs=state.regions.at(bases[1]);
        const auto literal=[](const Region& r) { return r.kind==RegionKind::Literal && r.initialized_all && r.extent.exact(); };
        const auto unknown_string=[](const Region& r) { return r.kind==RegionKind::External && r.terminated_string && r.native_entry_string_source && !r.native_entry_argv_invalidated; };
        // Preserve the exact ordinary replay of known literal/known literal
        // comparisons. The source startup-backed unknown string is the first
        // admitted readonly range; no authority is inferred from its type.
        if (!((literal(lhs) && unknown_string(rhs)) || (literal(rhs) && unknown_string(lhs)))) return reject(__LINE__);
        const auto pure_block=[&](const Function::BasicBlock& block) {
            for (const auto& ins:block.instructions) {
                switch (ins.kind) {
                case I::Kind::Integer:case I::Kind::Boolean:case I::Kind::ZeroInitialize:case I::Kind::NullPointer:
                case I::Kind::FieldAddress:case I::Kind::Allocate:case I::Kind::Load:case I::Kind::Store:break;
                case I::Kind::Conversion:
                    if (ins.operand_type.pointer_depth!=ins.type.pointer_depth && (ins.operand_type.pointer_depth || ins.type.pointer_depth)) return false;
                    break;
                case I::Kind::PointerOffset:if (!element_offsets.contains(&ins)) return false;break;
                case I::Kind::Binary:if (&ins!=condition && &ins!=mismatch && &ins!=increment) return false;break;
                default:return false;
                }
            }
            return true;
        };
        if (!pure_block(test)) return reject(__LINE__);
        for (auto id:*body) if (!pure_block(fn.blocks.at(id.index()))) return reject(__LINE__);
        prefix_note("equality_candidate",__LINE__);
    }
    if (!prefix_writes.empty() && (early || recursive_arithmetic || has_nonlocal_call ||
        !state.pending_relinquish.empty() || !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        std::any_of(carried.begin(),carried.end(),[&](const auto& cell){
            const auto& region=state.regions.at(cell.first);
            return region.owner_frame!=frame.id || region.storage_frame!=frame.id;
        }) || std::any_of(body->begin(),body->end(),[&](Block block){
            return fn.blocks.at(block.index()).terminator.kind!=Term::Kind::Branch;
        }))) return (prefix_note("check_block",__LINE__),false);
    struct CoupledReceiver {
        Id receiver{}, length{}, capacity{}, data{}, backing{}, rank{};
        Value capacity_value;
        AffineBound capacity_bound;
        Interval capacity_range;
    };
    std::optional<CoupledReceiver> coupled;
    if (receiver_call) {
        if (recursive_arithmetic || nonlocal_calls!=1 || !prefix_writes.empty() || carried.size()!=1 ||
            !state.pending_relinquish.empty() || !state.native_scalar_resources.empty() ||
            !state.borrowed_native_regions.empty() || !state.held_mutexes.empty() ||
            !state.pending_mutex_acquires.empty() || !state.native_thread_observations.empty() ||
            // Keep this source-only proof isolated from native-domain
            // and retained registry identities, including unrelated
            // outstanding opaque/module/borrowed native generations.
            std::any_of(state.regions.begin(),state.regions.end(),[](const auto& entry){
                const auto& region=entry.second;
                return region.alive!=Liveness::Dead &&
                    (region.native_opaque || region.native_module_lease || region.borrowed_value);
            }) || std::any_of(body->begin(),body->end(),[&](Block block){
                return fn.blocks.at(block.index()).terminator.kind!=Term::Kind::Branch;
            })) return false;
        const auto rank=carried.begin()->first;
        const auto& counter=state.regions.at(rank).cells.at(0).value;
        const auto index=state.interval(counter);
        if (!index.exact() || index.low<0 || index.low>4096 ||
            carried.begin()->second.stores.size()!=1 ||
            state.regions.at(rank).owner_frame!=frame.id || state.regions.at(rank).storage_frame!=frame.id)
            return false;
        const auto candidate=frame.values.find(receiver_call->arguments.front().index());
        if (candidate==frame.values.end()) return false;
        const auto& receiver_address=candidate->second.address;
        if (receiver_address.kind!=AddressKind::Region || receiver_address.sum_member || receiver_address.offset_symbol ||
            !receiver_address.offset.exact() || receiver_address.offset.low!=0) return false;
        const auto receiver=receiver_address.region;
        const auto& root=state.regions.at(receiver);
        const auto* cls=program.find(root.object_type.class_type);
        if (!cls || !record(root.object_type) || root.kind!=RegionKind::Stack || root.owner_frame!=frame.id ||
            root.storage_frame!=frame.id || root.alive!=Liveness::Live || root.nullness!=Nullness::NonNull ||
            root.read_only || root.native_exposed || root.parent || root.backing || root.placement_object ||
            root.occupant || root.storage_ended || root.discarded_range || root.has_objects() ||
            !root.cells.empty() || !root.symbolic_cells.empty() || !root.possible_releases.empty()) return false;
        std::optional<Id> data,backing;
        // Discover the actual unique field carrying a reserved byte range.
        // Names and container/library identities do not participate.
        for (const auto& [slot,id]:root.fields) {
            if (slot>=cls->fields.size()) return false;
            const auto& field=state.regions.at(id);
            if (field.parent!=receiver || field.owner_frame!=root.owner_frame ||
                field.alive!=Liveness::Live || field.storage_ended || field.discarded_range ||
                field.native_exposed || field.read_only || field.backing || field.placement_object ||
                field.occupant || field.has_objects() || field.cells.size()!=1 || !field.cells.contains(0) ||
                !same_object_type(cls->fields[slot].type,field.object_type) ||
                !field.symbolic_cells.empty() || !field.possible_releases.empty()) return false;
            const auto& base=field.cells.at(0).value;
            auto pointee=base.type;
            if (pointee.pointer_depth) pointee.remove_pointers();
            pointee.reference_access=0;
            if (base.type.pointer_depth!=1 || builtin(pointee)!=K::kw_u08 ||
                base.address.kind!=AddressKind::Region || base.address.sum_member || base.address.offset_symbol ||
                !base.address.offset.exact() || base.address.offset.low!=0) continue;
            const auto& region=state.regions.at(base.address.region);
            if (region.kind!=RegionKind::Resource || region.parameter || region.family.empty() || !region.declared_bytes || region.owner_frame!=root.owner_frame ||
                region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.read_only ||
                !region.readable || region.native_exposed || region.native_module_lease || region.foreign_consumed ||
                region.borrowed_value || region.initialization_forgotten || region.storage_ended ||
                region.discarded_range || region.parent || region.backing || region.placement_object ||
                region.occupant || region.has_objects() || !region.scalar_lifetimes.empty() ||
                !region.ended_objects.empty() || !region.object_regions.empty() ||
                !region.retired_prefixes.empty() || region.retired_typed_prefix ||
                !region.possible_releases.empty()) continue;
            if (data) return false;
            data=id;backing=base.address.region;
        }
        if (!data || !backing) return false;
        const auto& bytes=state.regions.at(*backing);
        const auto extent=affine_interval(state,state.extent(bytes),bytes.extent_symbol);
        if (!extent || !bytes.extent_symbol) return false;
        std::optional<Id> capacity;
        Value capacity_value;
        // Prefer the actual extent symbol. A coincidentally equal length
        // or sibling value cannot stand in for the reserve capacity.
        for (const auto& [slot,id]:root.fields) {
            const auto& value=state.regions.at(id).cells.at(0).value;
            if (same_object_type(value.type,counter.type) && value.symbol==bytes.extent_symbol) {
                if (capacity) return false;
                capacity=id;capacity_value=value;
            }
        }
        if (!capacity) {
            for (const auto& [slot,id]:root.fields) {
                const auto& value=state.regions.at(id).cells.at(0).value;
                if (!same_object_type(value.type,counter.type) || !value.symbol) continue;
                const auto bound=affine_value(state,value);
                if (bound && affine_equal(state,*bound,*extent)) {
                    if (capacity) return false;
                    capacity=id;capacity_value=value;
                }
            }
        }
        if (!capacity || !capacity_value.symbol) return false;
        const auto limit=affine_value(state,capacity_value);
        const auto limit_range=state.interval(capacity_value);
        const auto current=affine_value(state,counter);
        if (!limit || !current || !limit_range.bounded() || limit_range.low<0 || limit_range.high>4096 ||
            !affine_equal(state,*limit,*extent) || !affine_order(state,{},*current) ||
            !affine_order(state,*current,*limit)) return false;
        std::optional<Id> length;
        for (const auto& [slot,id]:root.fields) {
            if (id==*capacity) continue;
            const auto& value=state.regions.at(id).cells.at(0).value;
            if (!same_object_type(value.type,counter.type)) continue;
            const auto bound=affine_value(state,value);
            if (bound && affine_equal(state,*bound,*current)) {
                if (length) return false; // no ambiguous coupled field
                length=id;
            }
        }
        if (!length) return false;
        // Base: establish actual initialized bytes [0,i), not merely live
        // placement storage. The bounded scan checks existing facts, does
        // not execute the source loop or manufacture any initialized value.
        for (i64 j=0;j<index.low;++j) {
            const auto cell=bytes.cells.find(j);
            const Address address{AddressKind::Region,*backing,{j,j}};
            if (!bytes.initialized_all && (cell==bytes.cells.end() ||
                builtin(cell->second.type)!=K::kw_u08 || cell->second.type.pointer_depth) &&
                !initialized_range(state,bytes,address,1)) return false;
        }
        for (const auto& [id,other]:state.regions) if (id!=*backing && other.alive!=Liveness::Dead) {
            if (other.parent==*backing || other.backing==*backing) return false;
            if ((other.kind==RegionKind::Parameter || other.kind==RegionKind::External) &&
                (!other.cells.empty() || !other.symbolic_cells.empty() || other.initialized_all ||
                    !other.initialized_ranges.empty() || other.has_objects()) &&
                !state.disjoint.contains(pair(id,*backing))) return false;
        }
        const MathRange invariant{math_integer(0),math_integer(limit_range.high)};
        if (!within_math(invariant,integer_domain(builtin(counter.type),integer_width(builtin(counter.type),pointer_size))))
            return false;
        carried.begin()->second.invariant=invariant;
        coupled=CoupledReceiver{receiver,*length,*capacity,*data,*backing,rank,capacity_value,*limit,limit_range};
    }
    struct ByteCopy { Id rank{}; Value limit; AffineBound bound; };
    std::optional<ByteCopy> byte_copy;
    if (byte_copy_store) {
        if (early || recursive_arithmetic || receiver_call || has_nonlocal_call || !prefix_writes.empty() ||
            carried.size()!=1 || !body_if_true || !state.pending_relinquish.empty() ||
            !state.borrowed_native_regions.empty() || !state.native_scalar_resources.empty() ||
            !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty()) return false;
        // No other call, side exit or externally observable store is
        // admitted. Actual memory checks below still prove the access.
        for (const auto& [id,ins]:loop_defs) if (ins->kind==I::Kind::Call) return false;
        if (std::any_of(test.instructions.begin(),test.instructions.end(),
                [](const auto& ins){return ins.kind==I::Kind::Call;})) return false;
        for (auto block:*body) {
            const auto& b=fn.blocks.at(block.index());
            if (b.terminator.kind!=Term::Kind::Branch ||
                std::any_of(b.instructions.begin(),b.instructions.end(),[](const auto& ins){return ins.kind==I::Kind::Call;})) return false;
        }
        const auto rank=carried.begin()->first;
        const auto& counter=state.regions.at(rank).cells.at(0).value;
        const auto index=state.interval(counter);
        if (!index.exact() || index.low<0 || index.low>4096 ||
            carried.begin()->second.stores.size()!=1 || state.regions.at(rank).owner_frame!=frame.id ||
            state.regions.at(rank).storage_frame!=frame.id) return false;
        const auto predicate=loop_defs.find(test.terminator.condition.index());
        if (predicate==loop_defs.end() || predicate->second->kind!=I::Kind::Binary ||
            predicate->second->operation!=K::punc_lchevron || predicate->second->arguments.size()!=2) return false;
        const auto& args=predicate->second->arguments;
        const auto left=loop_defs.find(args.front().index());
        if (left==loop_defs.end() || left->second->kind!=I::Kind::Load || left->second->arguments.size()!=1 ||
            local_cell(left->second->arguments.front(),counter.type)!=rank) return false;
        const auto previous=frame.values.find(args.back().index());
        if (previous==frame.values.end() || !previous->second.symbol ||
            !same_object_type(previous->second.type,counter.type)) return false;
        const auto limit=previous->second;
        const auto bound=affine_value(state,limit);
        const auto range=state.interval(limit);
        const auto current=affine_value(state,counter);
        const auto& dest=state.regions.at(byte_copy_target);
        const auto& src=state.regions.at(byte_copy_source);
        const auto dest_extent=affine_interval(state,state.extent(dest),dest.extent_symbol);
        const auto src_extent=affine_interval(state,state.extent(src),src.extent_symbol);
        if (!bound || !current || !dest_extent || !src_extent || !range.bounded() ||
            range.low<0 || range.high>4096 || !affine_order(state,{},*current) ||
            !affine_order(state,*current,*bound) || !affine_order(state,*bound,*dest_extent) ||
            !affine_order(state,*bound,*src_extent)) return false;
        // Base: prove the actually initialized destination bytes visited
        // already. Do not copy unknown cells or their value facts.
        for (i64 j=0;j<index.low;++j) {
            const Address address{AddressKind::Region,byte_copy_target,{j,j}};
            const auto cell=dest.cells.find(j);
            if (!dest.initialized_all && (cell==dest.cells.end() || cell->second.type.pointer_depth ||
                builtin(cell->second.type)!=K::kw_u08) && !initialized_range(state,dest,address,1)) return false;
        }
        for (const auto& [id,r]:state.regions) if (r.alive!=Liveness::Dead) {
            if (r.parent==byte_copy_target || r.backing==byte_copy_target ||
                r.parent==byte_copy_source || r.backing==byte_copy_source) return false;
            if ((r.kind==RegionKind::Parameter || r.kind==RegionKind::External) &&
                (!r.cells.empty() || !r.symbolic_cells.empty() || r.initialized_all ||
                    !r.initialized_ranges.empty() || r.has_objects()) &&
                (!state.disjoint.contains(pair(id,byte_copy_target)) ||
                    !state.disjoint.contains(pair(id,byte_copy_source)))) return false;
            if (r.native_module_lease || r.native_opaque || r.borrowed_value) return false;
        }
        const MathRange invariant{math_integer(0),math_integer(range.high)};
        if (!within_math(invariant,integer_domain(builtin(counter.type),integer_width(builtin(counter.type),pointer_size)))) return false;
        carried.begin()->second.invariant=invariant;
        byte_copy=ByteCopy{rank,limit,*bound};
    }
    struct UniformFill {
        Id resource{}, rank{};
        Type type;
        i64 count{}, stride{};
        IntegerBits bits{};
    };
    std::optional<UniformFill> fill;
    // This extra precise projection is confined to the new field-owned
    // slice. Existing frame-local scratch inductions retain their exact
    // previous behavior and bounds.
    if (allow_uniform_fill && !field_prefix_owners.empty() &&
        prefix_writes.size()==1 && prefix_stores.size()==1 && carried.size()==1) {
        const auto target=*prefix_writes.begin(),rank=carried.begin()->first;
        const auto& region=state.regions.at(target);
        const auto& counter=state.regions.at(rank).cells.at(0).value;
        const auto& model=prefix_models.at(target);
        const auto& type=model.type;
        const auto count=affine_normalize(state,model.count);
        const auto index=state.interval(counter);
        const auto stride=size(type);
        // Keep exact values only when the representation can be bounded.
        // This is not a loop exploration bound: one inductive step will
        // prove all remaining elements, irrespective of concrete count.
        if (count.terms.empty() && count.constant>0 && count.constant<=4096 &&
            index.exact() && index.low>0 && index.low<=count.constant && stride && *stride>0 &&
            carried.begin()->second.stores.size()==1) {
            std::optional<llvm::APInt> constant;
            bool base=true;
            for (i64 j=0;j<index.low;++j) {
                const auto location=affine_product(j,*stride);
                const auto found=location?region.cells.find(*location):region.cells.end();
                if (found==region.cells.end() || !same_object_type(found->second.type,type)) {base=false;break;}
                const auto bits=exact_integer(found->second.value,state.interval(found->second.value),builtin(type),pointer_size);
                if (!bits || (constant && *constant!=*bits)) {base=false;break;}
                constant=*bits;
            }
            if (base && constant) {
                UniformFill candidate;candidate.resource=target;candidate.rank=rank;candidate.type=type;
                candidate.count=count.constant;candidate.stride=*stride;
                for (unsigned word=0;word<constant->getNumWords();++word)
                    candidate.bits[word]=constant->getRawData()[word];
                const auto domain=integer_domain(builtin(counter.type),integer_width(builtin(counter.type),pointer_size));
                const MathRange invariant{math_integer(0),math_integer(count.constant)};
                if (within_math(invariant,domain)) {
                    carried.begin()->second.invariant=invariant;
                    fill=candidate;
                    if (attempted_fill) *attempted_fill=true;
                }
            }
        }
    }
    if (recursive_arithmetic) {
        // A recursive invocation with a symbolic caller-owned integer can
        // otherwise multiply one outcome per arithmetic loop iteration at
        // every recursion level. Only widen when actual shared stack cells
        // are carried; closed/exact local computations keep their precision.
        if (std::none_of(carried.begin(),carried.end(),[&](const auto& entry) {
            return state.regions.at(entry.first).owner_frame!=frame.id && !entry.second.invariant.exact();
        })) return false;
    }
    // The widened iteration discards old loop SSA definitions. Do not lose
    // the ordinary allocation-site rejection for a previous live temporary.
    for (auto temporary:temporaries) {
        auto previous=frame.values.find(temporary);
        if (previous==frame.values.end()) continue;
        const auto& address=previous->second.address;
        if (address.kind!=AddressKind::Region || !state.regions.contains(address.region)) return false;
        const auto& region=state.regions.at(address.region);
        if (region.alive!=Liveness::Dead || !region.storage_ended) return false;
    }
    // Every outwardly moving bound may be widened to its full type-domain
    // limit once. Inductiveness is checked on the actual widened state, not
    // inferred from a syntactic counter pattern alone.
    for (usize attempt=0;attempt<=2*carried.size();++attempt) {
        State induction=state;
        induction.integer_expression_values.clear();
        induction.integer_expression_correlation_disabled=true;
        Frame iteration=frame;
        // Never allow a side exit to use an SSA value from one of the
        // previous explicit iterations instead of its actual prefix.
        for (const auto& [id,definition]:loop_defs) iteration.values.erase(id);
        std::vector<LoopExit> candidate_exits;
        induction.infer_requirements=false;
        induction.loop_read_bounds=state.loop_read_bounds;
        if (state.infer_requirements || !state.loop_read_bounds.empty()) {
            const auto stable=[&](const Value& value) {
                if (value.symbol && integer(value.type) && state.interval(value).low_known && state.interval(value).low>=0)
                    induction.loop_read_bounds.insert(value.symbol);
            };
            for (const auto& [symbol,parameter]:state.parameter_symbols)
                if (auto found=state.symbols.find(symbol);found!=state.symbols.end()) stable(found->second);
            for (const auto symbol:state.parameter_member_symbols)
                if (auto found=state.symbols.find(symbol);found!=state.symbols.end()) stable(found->second);
            for (const auto& [id,region]:state.regions) if (region.kind==RegionKind::Parameter && region.alive==Liveness::Live)
                for (const auto& [offset,cell]:region.cells) stable(cell.value);
        }
        // The loop may already have written any element. Forget precise
        // scalar values and data-dependent termination evidence at the
        // invariant header, including the eventual normal loop exit.
        // Live and initialized extent are already established and survive.
        std::map<Id,Region::TypedPrefix> invariant_prefixes;
        for (auto id:prefix_writes) {
            auto& region=induction.regions.at(id);
            if (!region.typed_prefix) {
                auto representation=prefix_models.at(id);
                if (representation.generation) return false;
                representation.generation=induction.fresh();
                region.typed_prefix=std::move(representation);
            }
            invariant_prefixes.emplace(id,*region.typed_prefix);
            region.cells.clear();region.symbolic_cells.clear();
            region.initialized_ranges.clear();
            region.literal_first_nul.reset();region.terminated_string.reset();
        }
        std::map<Id,Value> entry_values;
        for (const auto& [id,cell]:carried) {
            Value value;value.type=cell.type;
            if (wide_integer(builtin(cell.type),pointer_size)) set_math_range(value,cell.invariant);
            else value.range=project_math(cell.invariant);
            value=induction.remember(std::move(value));
            induction.regions.at(id).cells.at(0).value=value;
            entry_values.emplace(id,std::move(value));
        }
        if (coupled) {
            const auto& rank=entry_values.at(coupled->rank);
            induction.regions.at(coupled->length).cells.at(0).value=rank;
            induction.less_equal.emplace(rank.symbol,coupled->capacity_value.symbol);
            auto& bytes=induction.regions.at(coupled->backing);
            bytes.cells.clear();bytes.symbolic_cells.clear();
            bytes.initialized_all=false;bytes.initialized_ranges.clear();
            bytes.literal_first_nul.reset();bytes.terminated_string.reset();
            bytes.initialized_ranges.push_back({0,induction.interval(rank),rank.symbol});
        }
        if (byte_copy) {
            const auto& rank=entry_values.at(byte_copy->rank);
            induction.less_equal.emplace(rank.symbol,byte_copy->limit.symbol);
            auto& target=induction.regions.at(byte_copy_target);
            target.cells.clear();target.symbolic_cells.clear();
            target.initialized_all=false;target.initialized_ranges.clear();
            target.literal_first_nul.reset();target.terminated_string.reset();
            target.initialized_ranges.push_back({0,induction.interval(rank),rank.symbol});
        }
        const auto run_block=[&](const Function::BasicBlock& block,State& current,Frame& values)->bool {
            for (usize index=0;index<=block.instructions.size();++index) {
                budget(fn.span);
                for (const auto& event:fn.lifetime_ends) if (event.block==block.id && event.before_instruction==index) {
                    if (event.relocation_destination) return (prefix_note("inductive_step",__LINE__),false);
                    const auto a=lookup(values,event.address).address;
                    if (a.kind!=AddressKind::Region || a.sum_member || a.offset_symbol || !a.offset.exact() || a.offset.low!=0) return (prefix_note("inductive_step",__LINE__),false);
                    auto& r=current.regions.at(a.region);
                    if (r.kind!=RegionKind::Stack || r.owner_frame!=frame.id || r.storage_frame!=frame.id ||
                        r.alive!=Liveness::Live || !scalar(r.object_type) || r.parent || r.backing || r.placement_object ||
                        r.declared_bytes || r.discarded_range || r.occupant || r.has_objects() || !r.object_regions.empty() ||
                        current.pending_relinquish.contains(a.region)) return (prefix_note("inductive_step",__LINE__),false);
                    r.storage_ended=true;
                    end_stack(current,a.region,event.span);
                }
                if (index==block.instructions.size()) break;
                const auto& ins=block.instructions[index];
                if (ins.kind==I::Kind::Call) {
                    const auto* callee=program.find(ins.callee);
                    std::vector<Value> args;
                    for (auto arg:ins.arguments) {
                        auto value=lookup(values,arg);
                        if (!scalar(value.type)) return (prefix_note("inductive_step",__LINE__),false);
                        args.push_back(std::move(value));
                    }
                    if (coupled && &ins==receiver_call) {
                        if (args.empty() || args.front().address.kind!=AddressKind::Region ||
                            args.front().address.region!=coupled->receiver || args.front().address.sum_member ||
                            args.front().address.offset_symbol || !args.front().address.offset.exact() ||
                            args.front().address.offset.low!=0 || receiver_trace) return (prefix_note("inductive_step",__LINE__),false);
                        ReceiverTrace trace{coupled->receiver,coupled->length,coupled->capacity,coupled->data,
                            coupled->backing,entry_values.at(coupled->rank).symbol,current.next_id};
                        receiver_trace=&trace;
                        struct ResetReceiverTrace {
                            ReceiverTrace*& pointer;
                            ~ResetReceiverTrace(){pointer=nullptr;}
                        } reset{receiver_trace};
                        auto outcomes=call(*callee,std::move(current),args,frame.id,ins.span);
                        if (outcomes.size()!=1 || outcomes.front().terminated ||
                            trace.length_writes!=1 || trace.byte_writes!=1) return (prefix_note("inductive_step",__LINE__),false);
                        if (builtin(callee->return_type)==K::kw_bool) {
                            const auto success=outcomes.front().state().interval(outcomes.front().result);
                            if (!success.exact() || success.low!=1) return (prefix_note("inductive_step",__LINE__),false);
                        }
                        current=std::move(outcomes.front().state());
                        assign(values,ins.result,std::move(outcomes.front().result));
                        continue;
                    }
                    if (native_sleep_observation(*callee)) {
                        if (!scheduling_context(current) || args.size()!=1 ||
                            args[0].type.pointer_depth || args[0].type.reference_access || builtin(args[0].type)!=K::kw_u32 ||
                            args[0].address.kind!=AddressKind::Unknown || args[0].function || args[0].payload ||
                            args[0].record_elements || args[0].array_elements) return (prefix_note("inductive_step",__LINE__),false);
                        auto outcomes=call(*callee,std::move(current),args,frame.id,ins.span);
                        if (outcomes.size()!=1 || outcomes.front().terminated ||
                            !scheduling_context(outcomes.front().state())) return (prefix_note("inductive_step",__LINE__),false);
                        current=std::move(outcomes.front().state());
                        assign(values,ins.result,std::move(outcomes.front().result));
                        continue;
                    }
                    const auto* linear=linear_summary(*callee);
                    const bool branching_readonly=readonly_helper(*callee) && (!linear || linear->writes_external);
                    if (branching_readonly) {
                        auto outcomes=call(*callee,current,args,frame.id,ins.span);
                        if (outcomes.empty() || std::any_of(outcomes.begin(),outcomes.end(),[](const auto& result) {return result.terminated;}))
                            return (prefix_note("inductive_step",__LINE__),false);
                        if (outcomes.size()==1) {
                            // Preserve exact value identity and relational
                            // conditions for a single deterministic outcome.
                            current=std::move(outcomes.front().state());
                            assign(values,ins.result,std::move(outcomes.front().result));
                            continue;
                        }
                        // The effect check forbids all observable writes.
                        // Preserve the entry state, collect every path's
                        // requirements, and conservatively join only the
                        // scalar return range (never pointer identity).
                        const auto kind=builtin(ins.type);
                        auto joined=mathematical_range(outcomes.front().state(),outcomes.front().result,kind,pointer_size);
                        for (const auto& result:outcomes) {
                            current.quantified_read_ok &= result.state().quantified_read_ok;
                            const auto range=mathematical_range(result.state(),result.result,kind,pointer_size);
                            joined.low=math_min(joined.low,range.low);joined.high=math_max(joined.high,range.high);
                            for (const auto& requirement:result.state().requirements)
                                current.require(requirement);
                            for (const auto& requirement:result.state().requirement_origins)
                                current.require(requirement.message,requirement.span);
                        }
                        Value result;result.type=ins.type;set_math_range(result,joined);
                        assign(values,ins.result,current.remember(std::move(result)));
                    } else {
                        auto outcomes=(closed_scalar_function(*callee) || (linear && !linear->writes_external))
                            ? call(*callee,std::move(current),args,frame.id,ins.span)
                            : primitive_call(*callee,std::move(current),args,frame.id,ins.span);
                        if (outcomes.size()!=1 || outcomes.front().terminated) return (prefix_note("inductive_step",__LINE__),false);
                        current=std::move(outcomes.front().state());
                        assign(values,ins.result,std::move(outcomes.front().result));
                    }
                } else if (byte_copy && (&ins==byte_copy_load || &ins==byte_copy_store)) {
                    const auto address=lookup(values,ins.arguments.front()).address;
                    const auto index=affine_interval(current,address.offset,address.offset_symbol);
                    const auto rank=affine_value(current,entry_values.at(byte_copy->rank));
                    const bool reading=&ins==byte_copy_load;
                    if (address.kind!=AddressKind::Region || address.sum_member ||
                        address.region!=(reading?byte_copy_source:byte_copy_target) ||
                        !index || !rank || !affine_equal(current,*index,*rank)) return (prefix_note("inductive_step",__LINE__),false);
                    // In particular, the ordinary load must establish
                    // initialization of the actual source byte at i.
                    instruction(fn,ins,current,values);
                } else if (auto at=prefix_stores.find(&ins);at!=prefix_stores.end()) {
                    // Check the actual indexed designation on every
                    // representative iteration, not the syntactic base or
                    // a presumed count. This is a write to an already-live,
                    // already-initialized complete scalar.
                    const auto address=lookup(values,ins.arguments.front()).address;
                    const auto width=size(ins.type);
                    if (address.kind!=AddressKind::Region || address.region!=at->second || address.sum_member ||
                        !width || *width<=0 || !current.borrowed_native_regions.empty() ||
                        !current.native_scalar_resources.empty()) return (prefix_note("inductive_step",__LINE__),false);
                    const auto& before=current.regions.at(at->second);
                    const auto& original=state.regions.at(at->second);
                    if (before.alive!=Liveness::Live || before.nullness!=Nullness::NonNull ||
                        before.read_only || before.native_exposed!=original.native_exposed ||
                        before.native_global_publication!=original.native_global_publication ||
                        before.native_global_publication_blocked!=original.native_global_publication_blocked || before.compact_array_blocked!=original.compact_array_blocked || before.native_entry_argv_invalidated!=original.native_entry_argv_invalidated || before.native_entry_argv_count!=original.native_entry_argv_count || before.native_entry_string_source!=original.native_entry_string_source ||
                        (before.native_exposed && (!field_prefix_owners.contains(at->second) ||
                            !internal_source_global(current,before.native_global_publication))) || !before.typed_prefix ||
                        !same_object_type(before.typed_prefix->type,ins.type) ||
                        !typed_prefix_covers(current,before,address,*width) ||
                        !typed_prefix_initialized(current,before,address,*width)) return (prefix_note("inductive_step",__LINE__),false);
                    const auto value=lookup(values,ins.arguments.at(1));
                    if (!same_object_type(value.type,ins.type) || value.address.kind!=AddressKind::Unknown ||
                        value.function || value.payload || value.array_elements || value.record_elements) return (prefix_note("inductive_step",__LINE__),false);
                    if (fill) {
                        const auto rank=affine_value(current,entry_values.at(fill->rank));
                        const auto actual=typed_prefix_index(current,address,*width);
                        const auto bits=exact_integer(value,current.interval(value),builtin(value.type),pointer_size);
                        const auto expected=llvm::APInt(integer_width(builtin(fill->type),pointer_size),
                            llvm::ArrayRef<u64>(fill->bits.data(),(integer_width(builtin(fill->type),pointer_size)+63)/64));
                        if (at->second!=fill->resource || !rank || !actual ||
                            !affine_equal(current,*rank,*actual) || !bits || *bits!=expected) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    // Ordinary checked store evaluates alignment, bounds,
                    // retained-native storage and the exact lifetime
                    // generation. No memory transfer rule is bypassed.
                    instruction(fn,ins,current,values);
                    const auto& after=current.regions.at(at->second);
                    if (!after.typed_prefix || after.alive!=Liveness::Live ||
                        after.nullness!=Nullness::NonNull || after.storage_ended || after.discarded_range ||
                        after.kind!=original.kind || after.owner_frame!=original.owner_frame ||
                        after.extent!=original.extent || after.extent_symbol!=original.extent_symbol ||
                        after.alignment!=original.alignment || after.alignment_symbol!=original.alignment_symbol ||
                        after.native_exposed!=original.native_exposed ||
                        after.native_global_publication!=original.native_global_publication ||
                        after.native_global_publication_blocked!=original.native_global_publication_blocked || after.compact_array_blocked!=original.compact_array_blocked || after.native_entry_argv_invalidated!=original.native_entry_argv_invalidated || after.native_entry_argv_count!=original.native_entry_argv_count || after.native_entry_string_source!=original.native_entry_string_source ||
                        after.read_only || !after.readable ||
                        !current.borrowed_native_regions.empty() ||
                        after.typed_prefix->generation!=invariant_prefixes.at(at->second).generation ||
                        !same_object_type(after.typed_prefix->type,invariant_prefixes.at(at->second).type) ||
                        after.typed_prefix->count!=invariant_prefixes.at(at->second).count ||
                        after.typed_prefix->initialized!=invariant_prefixes.at(at->second).initialized)
                        return (prefix_note("inductive_step",__LINE__),false);
                } else instruction(fn,ins,current,values);
            }
            return true;
        };
        try {
            if (!run_block(test,induction,iteration)) return (prefix_note("inductive_step",__LINE__),false);
            const auto condition=lookup(iteration,test.terminator.condition);
            if (condition.type.pointer_depth || builtin(condition.type)!=K::kw_bool) return (prefix_note("inductive_step",__LINE__),false);
            if (early) {
                // Avoid spending the entire explicit path budget on symbolic
                // scans with a side exit per element. Do not trade away the
                // exact results of small, known-bound loops for this shortcut.
                const auto symbolic_bound=[&](Id symbol) {
                    const auto found=induction.intervals.find(symbol);
                    return induction.loop_read_bounds.contains(symbol) && found!=induction.intervals.end() && !found->second.exact() &&
                        (!found->second.high_known || found->second.high>64);
                };
                if (!condition.condition || (!symbolic_bound(condition.condition->left) && !symbolic_bound(condition.condition->right))) return (prefix_note("inductive_step",__LINE__),false);
            }
            if (byte_copy) {
                const auto& args=loop_defs.at(test.terminator.condition.index())->arguments;
                const auto actual_rank=affine_value(induction,lookup(iteration,args.front()));
                const auto actual_limit=affine_value(induction,lookup(iteration,args.back()));
                const auto rank=affine_value(induction,entry_values.at(byte_copy->rank));
                if (!actual_rank || !actual_limit || !rank ||
                    !affine_equal(induction,*actual_rank,*rank) ||
                    !affine_equal(induction,*actual_limit,byte_copy->bound)) return (prefix_note("inductive_step",__LINE__),false);
            }
            auto exiting=induction;
            const bool can_exit=assume(exiting,condition,!body_if_true,test.terminator.span);
            if (!assume(induction,condition,body_if_true,test.terminator.span)) return (prefix_note("inductive_step",__LINE__),false);
            auto exit_frame=iteration;
            for (auto block:*body) {
                const auto& current=fn.blocks.at(block.index());
                if (!run_block(current,induction,iteration)) return (prefix_note("inductive_step",__LINE__),false);
                const auto& term=current.terminator;
                if (term.kind!=Term::Kind::ConditionalBranch) continue;
                const auto condition=lookup(iteration,term.condition);
                if (condition.type.pointer_depth || builtin(condition.type)!=K::kw_bool) return (prefix_note("inductive_step",__LINE__),false);
                const bool continues_if_true=can_return(term.target);
                auto exiting_early=induction;
                if (assume(exiting_early,condition,!continues_if_true,term.span))
                    candidate_exits.push_back({std::move(exiting_early),iteration,
                        continues_if_true?term.alternate_target:term.target});
                if (!assume(induction,condition,continues_if_true,term.span)) return (prefix_note("inductive_step",__LINE__),false);
            }
            for (auto temporary:temporaries) {
                const auto& a=iteration.values.at(temporary).address;
                if (a.kind!=AddressKind::Region || induction.regions.at(a.region).alive!=Liveness::Dead ||
                    !induction.regions.at(a.region).storage_ended) return (prefix_note("inductive_step",__LINE__),false);
            }
            if (!prefix_writes.empty()) {
                // All writes were either complete local scalar cells or the
                // checked owned scratch prefix. Verify ownership and range
                // obligations for every incoming identity survive. A read
                // may refine an incoming parameter but may not release it.
                if (induction.pending_relinquish!=state.pending_relinquish ||
                    !induction.borrowed_native_regions.empty() || !induction.native_scalar_resources.empty() ||
                    induction.has_children() || induction.child_first_id ||
                    induction.global_slots!=state.global_slots ||
                    induction.native_unknown_global_observer!=state.native_unknown_global_observer || induction.compact_array_unknown_observer!=state.compact_array_unknown_observer || induction.native_abort_observer!=state.native_abort_observer ||
                    induction.global_cleanup.size()!=state.global_cleanup.size()) return (prefix_note("inductive_step",__LINE__),false);
                for (const auto& [id,before]:state.regions) {
                    const auto found=induction.regions.find(id);
                    if (found==induction.regions.end()) return (prefix_note("inductive_step",__LINE__),false);
                    const auto& after=found->second;
                    if ((before.alive==Liveness::Live && after.alive!=Liveness::Live) ||
                        before.owner_frame!=after.owner_frame || before.storage_frame!=after.storage_frame ||
                        (!field_prefix_owners.empty() && (before.fields!=after.fields ||
                            before.object_type!=after.object_type || before.native_module_lease!=after.native_module_lease)) ||
                        before.backing!=after.backing || before.parent!=after.parent || before.occupant!=after.occupant ||
                        before.placement_object!=after.placement_object || before.storage_ended!=after.storage_ended ||
                        before.declared_bytes!=after.declared_bytes || before.discarded_range!=after.discarded_range ||
                        before.native_exposed!=after.native_exposed || before.native_global_publication!=after.native_global_publication ||
                        before.native_global_publication_blocked!=after.native_global_publication_blocked || before.compact_array_blocked!=after.compact_array_blocked || before.borrowed_value!=after.borrowed_value ||
                        before.foreign_consumed!=after.foreign_consumed || before.failure_storage!=after.failure_storage ||
                        before.failure_released!=after.failure_released || before.native_synchronous!=after.native_synchronous ||
                        before.native_inheritable!=after.native_inheritable || before.native_thread_dpi_context!=after.native_thread_dpi_context || before.native_entry_argv_count!=after.native_entry_argv_count || before.native_entry_string_source!=after.native_entry_string_source || before.native_entry_argv_invalidated!=after.native_entry_argv_invalidated || before.possible_releases!=after.possible_releases ||
                        before.objects!=after.objects || before.object_regions!=after.object_regions ||
                        before.ended_objects!=after.ended_objects || before.scalar_lifetimes!=after.scalar_lifetimes ||
                        before.retired_typed_prefix!=after.retired_typed_prefix ||
                        before.retired_prefixes.size()!=after.retired_prefixes.size() ||
                        (!invariant_prefixes.contains(id) && before.typed_prefix.has_value()!=after.typed_prefix.has_value()) ||
                        before.class_tail.has_value()!=after.class_tail.has_value() ||
                        before.native_opaque.has_value()!=after.native_opaque.has_value()) return (prefix_note("inductive_step",__LINE__),false);
                    for (usize index=0;index<before.retired_prefixes.size();++index) {
                        const auto& a=before.retired_prefixes[index];const auto& b=after.retired_prefixes[index];
                        if (a.first!=b.first || a.last!=b.last || a.generation!=b.generation) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    const auto expected=invariant_prefixes.find(id);
                    const auto* prefix=expected==invariant_prefixes.end()?
                        (before.typed_prefix?&*before.typed_prefix:nullptr):&expected->second;
                    if (prefix && (!after.typed_prefix || prefix->generation!=after.typed_prefix->generation ||
                        prefix->type!=after.typed_prefix->type ||
                        prefix->count!=after.typed_prefix->count ||
                        prefix->initialized!=after.typed_prefix->initialized)) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.class_tail && (before.class_tail->type!=after.class_tail->type ||
                        before.class_tail->first!=after.class_tail->first || before.class_tail->end!=after.class_tail->end ||
                        before.class_tail->end_symbol!=after.class_tail->end_symbol ||
                        before.class_tail->opaque_input!=after.class_tail->opaque_input)) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.native_opaque && (before.native_opaque->domain!=after.native_opaque->domain ||
                        before.native_opaque->generation!=after.native_opaque->generation ||
                        before.native_opaque->retained_storage!=after.native_opaque->retained_storage ||
                        before.native_opaque->retained_handles!=after.native_opaque->retained_handles ||
                        before.native_opaque->handles_installed!=after.native_opaque->handles_installed)) return (prefix_note("inductive_step",__LINE__),false);
                }
                for (const auto& [id,region]:induction.regions)
                    if (!state.regions.contains(id) && region.alive!=Liveness::Dead &&
                        !(region.kind==RegionKind::Parameter && region.quantified_read_origin &&
                          !region.owner_frame && !region.has_objects())) return (prefix_note("inductive_step",__LINE__),false);
            }
            if (byte_copy) {
                const auto& rank=entry_values.at(byte_copy->rank);
                const auto prior=affine_value(induction,rank);
                const auto next=affine_value(induction,induction.regions.at(byte_copy->rank).cells.at(0).value);
                const auto successor=prior?affine_add(*prior,AffineBound{{},1}):std::optional<AffineBound>{};
                const auto exit_rank=affine_value(exiting,rank);
                if (!next || !successor || !affine_equal(induction,*next,*successor) ||
                    !affine_order(induction,{},*next) || !affine_order(induction,*next,byte_copy->bound) ||
                    !can_exit || !exit_rank || !affine_equal(exiting,*exit_rank,byte_copy->bound)) return (prefix_note("inductive_step",__LINE__),false);
            }
            if (coupled) {
                const auto& rank=entry_values.at(coupled->rank);
                const auto prior=affine_value(induction,rank);
                const auto next_rank=affine_value(induction,induction.regions.at(coupled->rank).cells.at(0).value);
                const auto next_length=affine_value(induction,induction.regions.at(coupled->length).cells.at(0).value);
                const auto successor=prior?affine_add(*prior,AffineBound{{},1}):std::optional<AffineBound>{};
                if (!next_rank || !next_length || !successor ||
                    !affine_equal(induction,*next_rank,*successor) || !affine_equal(induction,*next_length,*successor) ||
                    !affine_order(induction,{},*successor) ||
                    !affine_order(induction,*successor,coupled->capacity_bound)) return (prefix_note("inductive_step",__LINE__),false);
                const auto exit_rank=affine_value(exiting,rank);
                if (!can_exit || !exit_rank || !affine_equal(exiting,*exit_rank,coupled->capacity_bound)) return (prefix_note("inductive_step",__LINE__),false);
            }
            if (coupled || byte_copy) {
                const auto changed_backing=coupled?coupled->backing:byte_copy_target;
                const auto changed_rank=coupled?coupled->rank:byte_copy->rank;
                const auto changed_length=coupled?coupled->length:Id{};
                // The checked step observed exactly one actual byte write
                // and either the coupled length update or local rank update.
                // The scoped call step checked precisely one actual write
                // at i and one length update, rejected every other existing
                // write/opaque effect, and used no lifetime transition.
                // Independently verify all incoming identities remain live
                // with identical ownership and topology; new live storage
                // is not an allowed effect of this step.
                if (induction.pending_relinquish!=state.pending_relinquish ||
                    induction.global_slots!=state.global_slots ||
                    induction.native_unknown_global_observer!=state.native_unknown_global_observer || induction.compact_array_unknown_observer!=state.compact_array_unknown_observer || induction.native_abort_observer!=state.native_abort_observer ||
                    induction.global_cleanup.size()!=state.global_cleanup.size() ||
                    !induction.borrowed_native_regions.empty() || !induction.native_scalar_resources.empty() ||
                    induction.has_children() || induction.child_first_id || !induction.mutexes.empty() ||
                    !induction.held_mutexes.empty() || !induction.pending_mutex_acquires.empty() ||
                    !induction.abstract_fields.empty() || !induction.abstract_distinct.empty() ||
                    induction.native_thread_observations!=state.native_thread_observations ||
                    induction.current_thread_identity!=state.current_thread_identity ||
                    induction.child_context!=state.child_context || induction.child_entry!=state.child_entry ||
                    induction.child_graph_roots!=state.child_graph_roots || induction.child_graph_regions!=state.child_graph_regions ||
                    induction.child_shared_mutex_regions!=state.child_shared_mutex_regions ||
                    induction.child_reads!=state.child_reads || induction.child_writes!=state.child_writes ||
                    induction.child_atomic_reads!=state.child_atomic_reads || induction.child_atomic_writes!=state.child_atomic_writes ||
                    induction.protected_by!=state.protected_by || induction.lock_order!=state.lock_order ||
                    induction.running_program!=state.running_program || induction.normal_termination!=state.normal_termination ||
                    induction.independent_library_globals!=state.independent_library_globals ||
                    induction.inferred_byte_effects.size()!=state.inferred_byte_effects.size() ||
                    induction.inferred_independent_object_ends.size()!=state.inferred_independent_object_ends.size())
                    return (prefix_note("inductive_step",__LINE__),false);
                for (usize index=0;index<state.global_cleanup.size();++index)
                    if (state.global_cleanup[index].function!=induction.global_cleanup[index].function ||
                        state.global_cleanup[index].slot!=induction.global_cleanup[index].slot) return (prefix_note("inductive_step",__LINE__),false);
                const auto same_value=[&](auto&& self,const Value& before,const Value& after)->bool {
                    const auto a=preservation_value(state,before),b=preservation_value(induction,after);
                    if (!a || !b || *a!=*b) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.address.prefix_origin || after.address.prefix_origin) {
                        if (!before.address.prefix_origin || !after.address.prefix_origin ||
                            *before.address.prefix_origin!=*after.address.prefix_origin) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    if (before.payload && (!after.payload || !self(self,*before.payload,*after.payload))) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.record_elements && !after.record_elements) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.record_elements) for (const auto& [slot,value]:*before.record_elements) {
                        const auto found=after.record_elements->find(slot);
                        if (found==after.record_elements->end() || !self(self,value,found->second)) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    if (before.array_elements && !after.array_elements) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.array_elements) for (const auto& [slot,value]:*before.array_elements) {
                        const auto found=after.array_elements->find(slot);
                        if (found==after.array_elements->end() || !self(self,value,found->second)) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    return true;
                };
                const auto same_cells=[&](const auto& before,const auto& after) {
                    if (before.size()!=after.size()) return (prefix_note("inductive_step",__LINE__),false);
                    for (const auto& [offset,cell]:before) {
                        const auto match=after.find(offset);
                        if (match==after.end() || match->second.type!=cell.type ||
                            !same_value(same_value,cell.value,match->second.value)) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    return true;
                };
                for (const auto& [id,before]:state.regions) {
                    const auto found=induction.regions.find(id);
                    if (found==induction.regions.end()) return (prefix_note("inductive_step",__LINE__),false);
                    const auto& after=found->second;
                    if (before.alive!=after.alive || before.kind!=after.kind ||
                        before.owner_frame!=after.owner_frame || before.storage_frame!=after.storage_frame ||
                        before.object_type!=after.object_type || before.nullness!=after.nullness ||
                        before.family!=after.family || before.parameter!=after.parameter ||
                        before.parameter_path!=after.parameter_path || before.all_ones_address!=after.all_ones_address ||
                        before.backing_offset!=after.backing_offset || before.alignment_by_extent!=after.alignment_by_extent ||
                        before.requires_explicit_backing!=after.requires_explicit_backing ||
                        before.class_range_known!=after.class_range_known ||
                        before.quantified_read_origin!=after.quantified_read_origin || before.quantified_index!=after.quantified_index ||
                        before.sum_generation!=after.sum_generation ||
                        before.parent!=after.parent || before.backing!=after.backing || before.fields!=after.fields ||
                        before.occupant!=after.occupant || before.placement_object!=after.placement_object ||
                        before.storage_ended!=after.storage_ended || before.discarded_range!=after.discarded_range ||
                        before.declared_bytes!=after.declared_bytes || before.native_exposed!=after.native_exposed || before.native_global_publication!=after.native_global_publication ||
                        before.native_global_publication_blocked!=after.native_global_publication_blocked || before.compact_array_blocked!=after.compact_array_blocked ||
                        before.native_module_lease!=after.native_module_lease ||
                        before.native_synchronous!=after.native_synchronous || before.native_inheritable!=after.native_inheritable || before.native_thread_dpi_context!=after.native_thread_dpi_context || before.native_entry_argv_count!=after.native_entry_argv_count || before.native_entry_string_source!=after.native_entry_string_source || before.native_entry_argv_invalidated!=after.native_entry_argv_invalidated ||
                        before.read_only!=after.read_only || before.readable!=after.readable ||
                        before.parameter_typed_lifetime!=after.parameter_typed_lifetime ||
                        before.borrowed_value!=after.borrowed_value || before.initialization_forgotten!=after.initialization_forgotten ||
                        before.failure_storage!=after.failure_storage || before.failure_released!=after.failure_released ||
                        before.foreign_consumed!=after.foreign_consumed || before.possible_releases!=after.possible_releases ||
                        before.extent!=after.extent || before.extent_symbol!=after.extent_symbol ||
                        before.alignment!=after.alignment || before.alignment_symbol!=after.alignment_symbol ||
                        before.objects!=after.objects || before.object_regions!=after.object_regions ||
                        before.scalar_lifetimes!=after.scalar_lifetimes || before.ended_objects!=after.ended_objects ||
                        before.typed_prefix.has_value()!=after.typed_prefix.has_value() ||
                        before.retired_typed_prefix!=after.retired_typed_prefix ||
                        before.retired_prefixes.size()!=after.retired_prefixes.size() ||
                        before.class_tail.has_value()!=after.class_tail.has_value() ||
                        before.native_opaque.has_value()!=after.native_opaque.has_value()) return (prefix_note("inductive_step",__LINE__),false);
                    if (before.typed_prefix && (before.typed_prefix->type!=after.typed_prefix->type ||
                        before.typed_prefix->generation!=after.typed_prefix->generation ||
                        before.typed_prefix->count!=after.typed_prefix->count ||
                        before.typed_prefix->initialized!=after.typed_prefix->initialized)) return (prefix_note("inductive_step",__LINE__),false);
                    for (usize index=0;index<before.retired_prefixes.size();++index) {
                        const auto& original=before.retired_prefixes[index];const auto& preserved=after.retired_prefixes[index];
                        if (original.first!=preserved.first || original.last!=preserved.last ||
                            original.generation!=preserved.generation) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    if (before.class_tail) {
                        const auto& x=*before.class_tail;const auto& y=*after.class_tail;
                        if (x.type!=y.type || x.first!=y.first || x.end!=y.end || x.end_symbol!=y.end_symbol ||
                            x.opaque_input!=y.opaque_input ||
                            ((!x.opaque_input || x.prototype.type.class_type || y.prototype.type.class_type ||
                                x.prototype.symbol || y.prototype.symbol) &&
                                !same_value(same_value,x.prototype,y.prototype))) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    if (before.native_opaque) {
                        const auto& x=*before.native_opaque;const auto& y=*after.native_opaque;
                        if (x.domain!=y.domain || x.generation!=y.generation ||
                            x.retained_storage!=y.retained_storage || x.retained_handles!=y.retained_handles ||
                            x.handles_installed!=y.handles_installed) return (prefix_note("inductive_step",__LINE__),false);
                    }
                    if (id!=changed_backing) {
                        if (before.initialized_all!=after.initialized_all ||
                            before.initialized_ranges.size()!=after.initialized_ranges.size() ||
                            before.literal_first_nul!=after.literal_first_nul ||
                            before.terminated_string.has_value()!=after.terminated_string.has_value()) return (prefix_note("inductive_step",__LINE__),false);
                        for (usize index=0;index<before.initialized_ranges.size();++index) {
                            const auto& x=before.initialized_ranges[index];const auto& y=after.initialized_ranges[index];
                            if (x.offset!=y.offset || x.count!=y.count || x.count_symbol!=y.count_symbol) return (prefix_note("inductive_step",__LINE__),false);
                        }
                        if (before.terminated_string) {
                            const auto& x=*before.terminated_string;const auto& y=*after.terminated_string;
                            if (x.length!=y.length || x.first!=y.first || x.preserve_frame!=y.preserve_frame ||
                                x.suffixes.size()!=y.suffixes.size()) return (prefix_note("inductive_step",__LINE__),false);
                            for (const auto& [offset,suffix]:x.suffixes) {
                                const auto match=y.suffixes.find(offset);
                                if (match==y.suffixes.end() || suffix.length!=match->second.length ||
                                    suffix.terminator!=match->second.terminator) return (prefix_note("inductive_step",__LINE__),false);
                            }
                        }
                        if (id!=changed_rank && id!=changed_length && before.alive!=Liveness::Dead &&
                            (!same_cells(before.cells,after.cells) || !same_cells(before.symbolic_cells,after.symbolic_cells)))
                            return (prefix_note("inductive_step",__LINE__),false);
                    }
                }
                for (const auto& [id,region]:induction.regions)
                    if (!state.regions.contains(id) && region.alive!=Liveness::Dead) return (prefix_note("inductive_step",__LINE__),false);
                if (byte_copy) {
                    auto& target=exiting.regions.at(byte_copy_target);
                    target.initialized_ranges.clear();
                    target.initialized_ranges.push_back({0,exiting.interval(byte_copy->limit),byte_copy->limit.symbol});
                }
            }
            if (coupled) {
                const auto& rank=entry_values.at(coupled->rank);
                for (auto field:{coupled->data,coupled->capacity}) {
                    const auto a=preservation_value(state,state.regions.at(field).cells.at(0).value);
                    const auto b=preservation_value(induction,induction.regions.at(field).cells.at(0).value);
                    if (!a || !b || *a!=*b) return (prefix_note("inductive_step",__LINE__),false);
                }
                auto& bytes=exiting.regions.at(coupled->backing);
                bytes.initialized_ranges.clear();
                bytes.initialized_ranges.push_back({0,exiting.interval(coupled->capacity_value),coupled->capacity_value.symbol});
                // Equality is established by the actual false guard and
                // invariant. Retain the correlation explicitly for the
                // next caller operation (including a capacity branch).
                exiting.less_equal.emplace(rank.symbol,coupled->capacity_value.symbol);
                exiting.less_equal.emplace(coupled->capacity_value.symbol,rank.symbol);
            }
            for (const auto& [target,bearer]:field_prefix_transit_owners) {
                const auto& before=state.regions.at(bearer);
                const auto& after=induction.regions.at(bearer);
                if (after.alive!=Liveness::Live || !after.cells.contains(0) ||
                    before.owner_frame!=after.owner_frame || before.storage_frame!=after.storage_frame ||
                    induction.regions.at(target).owner_frame!=state.regions.at(target).owner_frame) return (prefix_note("inductive_step",__LINE__),false);
                const auto a=preservation_value(state,before.cells.at(0).value);
                const auto b=preservation_value(induction,after.cells.at(0).value);
                if (!a || !b || *a!=*b) return (prefix_note("inductive_step",__LINE__),false);
            }
            for (const auto& [target,slot]:field_prefix_owners) {
                const auto& before=state.regions.at(slot);
                const auto& after=induction.regions.at(slot);
                if (after.alive!=Liveness::Live || !after.cells.contains(0) ||
                    after.object_type!=before.object_type || after.fields!=before.fields) return (prefix_note("inductive_step",__LINE__),false);
                const auto a=preservation_value(state,before.cells.at(0).value);
                const auto b=preservation_value(induction,after.cells.at(0).value);
                if (!a || !b || *a!=*b) return (prefix_note("inductive_step",__LINE__),false);
                for (auto ancestor=slot;ancestor;ancestor=state.regions.at(ancestor).parent) {
                    const auto& original=state.regions.at(ancestor);
                    const auto& preserved=induction.regions.at(ancestor);
                    if (preserved.alive!=Liveness::Live || original.object_type!=preserved.object_type ||
                        original.fields!=preserved.fields || original.read_only!=preserved.read_only ||
                        original.nullness!=preserved.nullness || original.native_exposed!=preserved.native_exposed || original.native_global_publication!=preserved.native_global_publication ||
                        original.native_global_publication_blocked!=preserved.native_global_publication_blocked || original.compact_array_blocked!=preserved.compact_array_blocked || original.native_entry_argv_invalidated!=preserved.native_entry_argv_invalidated || original.native_entry_argv_count!=preserved.native_entry_argv_count || original.native_entry_string_source!=preserved.native_entry_string_source ||
                        original.symbolic_cells.size()!=preserved.symbolic_cells.size() ||
                        original.cells.size()!=preserved.cells.size()) return (prefix_note("inductive_step",__LINE__),false);
                }
            }
            if (fill) {
                const auto& next=induction.regions.at(fill->rank).cells.at(0).value;
                const auto prior=affine_value(induction,entry_values.at(fill->rank));
                const auto after=affine_value(induction,next);
                const auto successor=prior?affine_add(*prior,AffineBound{{},1}):std::optional<AffineBound>{};
                const AffineBound count{{},fill->count};
                if (!after || !successor || !affine_equal(induction,*after,*successor) ||
                    !affine_order(induction,{},*after) || !affine_order(induction,*after,count)) return (prefix_note("inductive_step",__LINE__),false);
                // The normal exit is the actual false loop guard, not a
                // fabricated termination. It must prove the whole prefix.
                const auto exit_index=affine_value(exiting,entry_values.at(fill->rank));
                if (!can_exit || !exit_index || !affine_equal(exiting,*exit_index,count)) return (prefix_note("inductive_step",__LINE__),false);
                auto& region=exiting.regions.at(fill->resource);
                Value constant;constant.type=fill->type;constant.range=numeric_type_range(fill->type);
                const auto kind=builtin(fill->type);
                const auto width=integer_width(kind,pointer_size);
                const llvm::APInt bits(width,llvm::ArrayRef<u64>(fill->bits.data(),(width+63)/64));
                set_exact_integer(constant,bits,signed_integer_kind(kind));
                constant=exiting.remember(std::move(constant));
                for (i64 j=0;j<fill->count;++j) {
                    const auto location=affine_product(j,fill->stride);
                    if (!location) return (prefix_note("inductive_step",__LINE__),false);
                    region.cells.insert_or_assign(*location,Cell{fill->type,constant});
                }
            }
            bool widen=false;
            for (auto& [id,cell]:carried) {
                const auto& r=induction.regions.at(id);
                if (r.alive!=Liveness::Live || !r.cells.contains(0)) return (prefix_note("inductive_step",__LINE__),false);
                const auto kind=builtin(cell.type);
                const auto width=integer_width(kind,pointer_size);
                const auto next=mathematical_range(induction,r.cells.at(0).value,kind,pointer_size);
                const auto domain=integer_domain(kind,width);
                if (fill && id==fill->rank) {
                    if (next.low.slt(cell.invariant.low) || next.high.sgt(cell.invariant.high)) return (prefix_note("inductive_step",__LINE__),false);
                    continue;
                }
                if ((coupled && id==coupled->rank) || (byte_copy && id==byte_copy->rank)) continue; // exact relational successor already checked

                if (next.low.slt(cell.invariant.low)) {cell.invariant.low=domain.low;widen=true;}
                if (next.high.sgt(cell.invariant.high)) {cell.invariant.high=domain.high;widen=true;}
            }
            if (widen) continue;
            if (!can_exit || (early && candidate_exits.empty()) || (recursive_arithmetic && !candidate_exits.empty())) return false;
            // A finite mathematical ranking measure: one carried integer
            // changes strictly in the same direction on every backedge.
            // Check the actual arithmetic range, including unsigned wrap,
            // rather than treating a syntactic subtraction as progress.
            bool progresses=fill.has_value() || coupled.has_value() || byte_copy.has_value(); // actual relational successor checked above
            for (const auto& [id,cell]:carried) {
                if (cell.stores.size()!=1) continue;
                auto source=loop_defs.find(cell.stores.front()->arguments.at(1).index());
                if (source==loop_defs.end()) continue;
                const auto& op=*source->second;
                if (op.kind!=I::Kind::Binary || op.arguments.size()!=2 ||
                    !same_object_type(op.type,cell.type) || !same_object_type(op.operand_type,cell.type) ||
                    (op.operation!=K::punc_plus && op.operation!=K::punc_minus)) continue;
                auto left=lookup(iteration,op.arguments[0]),right=lookup(iteration,op.arguments[1]);
                if (op.operation==K::punc_plus && right.symbol==entry_values.at(id).symbol) std::swap(left,right);
                if (!left.symbol || left.symbol!=entry_values.at(id).symbol || !same_object_type(left.type,cell.type) ||
                    !same_object_type(right.type,cell.type)) continue;
                const auto kind=builtin(cell.type);
                const auto width=integer_width(kind,pointer_size);
                const auto x=mathematical_range(induction,left,kind,pointer_size),y=mathematical_range(induction,right,kind,pointer_size);
                if (!(y.low.isStrictlyPositive() || y.high.isNegative())) continue;
                const auto next=op.operation==K::punc_plus?MathRange{x.low+y.low,x.high+y.high}:MathRange{x.low-y.high,x.high-y.low};
                if (within_math(next,integer_domain(kind,width))) {progresses=true;break;}
            }
            if (!progresses) return false;
            // A scalar loop summary discards speculative body facts. Never
            // discard the monotone loss of publication provenance caused by
            // a body pointer-to-integer conversion or native observer.
            if (induction.native_unknown_global_observer!=exiting.native_unknown_global_observer || induction.compact_array_unknown_observer!=exiting.compact_array_unknown_observer || induction.native_abort_observer!=exiting.native_abort_observer) return false;
            for (const auto& [id,original]:state.regions) {
                const auto backedge=induction.regions.find(id), normal=exiting.regions.find(id);
                if (backedge==induction.regions.end() || normal==exiting.regions.end() ||
                    backedge->second.native_global_publication!=normal->second.native_global_publication ||
                    backedge->second.native_global_publication_blocked!=normal->second.native_global_publication_blocked || backedge->second.compact_array_blocked!=normal->second.compact_array_blocked ||
                    backedge->second.native_entry_argv_invalidated!=normal->second.native_entry_argv_invalidated ||
                    backedge->second.native_entry_argv_count!=normal->second.native_entry_argv_count || backedge->second.native_entry_string_source!=normal->second.native_entry_string_source)
                    return false;
            }
            exiting.infer_requirements=state.infer_requirements;
            exiting.loop_read_bounds=state.loop_read_bounds;
            // The quantified read obligation is part of the function's
            // inferred entry contract even though the body snapshot itself
            // is intentionally discarded when we produce the loop exit.
            if (!prefix_writes.empty() || coupled || byte_copy) for (const auto& requirement:induction.requirements) exiting.require(requirement);
            for (const auto& requirement:induction.requirement_origins)
                exiting.require(requirement.message,requirement.span);
            for (auto& alternative:candidate_exits) {
                alternative.state.infer_requirements=state.infer_requirements;
                alternative.state.loop_read_bounds=state.loop_read_bounds;
                alternative.state.quantified_read_ok &= induction.quantified_read_ok;
                for (const auto& requirement:induction.requirement_origins)
                    alternative.state.require(requirement.message,requirement.span);
                alternative.state.effects.push_back("verified side exit of inductive loop");
            }
            exiting.effects.push_back(byte_copy?
                "verified disjoint byte-copy initialized prefix by actual checked source load, destination store, successor and normal-exit induction":
                coupled?
                "verified coupled receiver length and initialized byte prefix by actual checked source-call induction":
                (fill?
                "verified constant scalar prefix by base, actual checked store, successor and normal-exit induction":
                (prefix_writes.empty()?
                    "verified inductive loop with a strictly progressing finite integer bound and checked read-only memory access":
                    "verified finite integer loop with checked stores into initialized owned scalar scratch; element values conservatively forgotten")));
            exiting.quantified_read_ok &= induction.quantified_read_ok;
            // Discard speculative body facts; the continuing state is the
            // widened header filtered by its actual exit condition.
            for (auto value:body_defs) exit_frame.values.erase(value);
            state=std::move(exiting);frame=std::move(exit_frame);block_id=exit;
            side_exits=std::move(candidate_exits);
            if (equality_scan && prefix_trace) std::fprintf(stderr,
                "PROOF_PREFIX_TRACE function=%.*s header=%zu slice=equality_accepted line=%d entry_rank=%lld mismatch_exits=%zu normal_exits=1\n",
                static_cast<int>(prefix_trace_name.size()),prefix_trace_name.data(),header.index(),__LINE__,
                static_cast<long long>(equality_entry_rank),side_exits.size());
            return true;
        } catch (const Failure& failure) {
            if (prefix_trace) std::fprintf(stderr,"PROOF_PREFIX_TRACE checked_failure=%s\n",failure.error.message().c_str());
            return false;
        }
    }
    return false;
}


// Witness only precise values, never equate two independent unknowns merely
// because their abstract ranges match. An unchanged symbol retains its value
// identity; exact constants may also be reconstructed by a test.
std::optional<Engine::Json> Engine::preservation_value(const State& state, const Value& value) const {
    Json result = Json::array({value.type.class_type ? value.type.class_type.index()+1 : 0,
        value.type.pointer_depth, value.type.reference_access, value.type.mutable_pointers});
    if (value.record_elements || value.array_elements || value.alternative || value.integral_array_run) {
        if (value.integral_array_run) {
            const auto& run=*value.integral_array_run;
            if (!valid_integral_array_run(value.type,run)) return {};
            result.push_back(Json::array({"integral_array_run",run.first_index,run.index_step,run.count,
                run.first_value,run.value_step,value.array_initialized}));
        }
        if (value.record_elements) for (const auto& [slot, member] : *value.record_elements) {
            auto witness = preservation_value(state, member);
            if (!witness) return {};
            result.push_back(Json::array({"field", slot, *witness}));
        }
        if (value.array_elements) for (const auto& [slot, member] : *value.array_elements) {
            auto witness = preservation_value(state, member);
            if (!witness) return {};
            result.push_back(Json::array({"element", slot, *witness}));
        }
        if (value.alternative) {
            result.push_back(Json::array({"alternative", *value.alternative}));
            if (value.payload) {
                auto witness = preservation_value(state, *value.payload);
                if (!witness) return {};
                result.push_back(*witness);
            }
        }
        return result;
    }
    if (value.function) { result.push_back(Json::array({"function",value.function.index()+1})); return result; }
    if (value.type.pointer_depth) {
        const auto& address=value.address;
        if (address.kind==AddressKind::Null) result.push_back("null");
        else if (address.kind==AddressKind::Sentinel && value.symbol) result.push_back(Json::array({"sentinel",value.symbol}));
        else if (address.kind==AddressKind::Region &&
                 (address.offset.exact() || address.offset_symbol)) {
            // Region identity is a lifetime generation, not a byte address.
            result.push_back(Json::array({"region",address.region,address.offset_symbol,
                address.offset_symbol ? 0 : address.offset.low,
                address.sum_member ? Json(*address.sum_member) : Json(nullptr),address.sum_generation,
                address.scalar_lifetime,address.scalar_origin}));
        } else if (value.symbol) result.push_back(Json::array({"opaque_pointer_identity",value.symbol}));
        else return {};
        return result;
    }
    if (value.integer_bits) result.push_back(Json::array({"integer", *value.integer_bits}));
    else if (value.float_bits) result.push_back(Json::array({"floating", *value.float_bits}));
    else if (builtin(value.type)!=K::kw_f32 && builtin(value.type)!=K::kw_f64 && value.range.exact())
        result.push_back(Json::array({"exact",value.range.low}));
    else if (value.symbol) result.push_back(Json::array({"identity",value.symbol}));
    else return {};
    return result;
}
std::optional<Engine::Json> Engine::preservation_region(const State& state, const Region& region) const {
    if (region.alive!=Liveness::Live || region.kind==RegionKind::Parameter || region.kind==RegionKind::External ||
        region.discarded_range || region.declared_bytes || region.has_objects() ||
        !region.symbolic_cells.empty() || !region.initialized_ranges.empty()) return {};
    Json result = Json::array({static_cast<int>(region.kind),static_cast<int>(region.nullness),
        region.all_ones_address.has_value()?(*region.all_ones_address?2:1):0,
        region.native_synchronous,region.native_inheritable,region.native_thread_dpi_context,region.native_entry_argv_count,region.native_entry_string_source,region.native_entry_argv_invalidated,
        region.owner_frame,region.storage_frame,region.backing,region.backing_offset,region.occupant,
        region.storage_ended,region.placement_object,region.lexical_replacement_storage,region.parent,region.sum_generation,
        region.object_type.class_type ? region.object_type.class_type.index()+1 : 0,
        region.object_type.pointer_depth,region.object_type.reference_access,region.object_type.mutable_pointers,
        region.family,region.read_only,region.readable,region.native_module_lease,region.native_exposed,
        region.native_global_publication,region.native_global_publication_blocked,region.compact_array_blocked});
    if (region.kind==RegionKind::Literal && region.read_only) return result;
    const auto* cls=program.find(region.object_type.class_type);
    if (record(region.object_type) || structured_array(region.object_type)) {
        if (!cls) return {};
        const auto count=structured_array(region.object_type) ? cls->array_count : cls->fields.size();
        if (region.fields.size()!=count || !region.cells.empty()) return {};
        for (usize index=0;index<count;++index) {
            const auto field=region.fields.find(index);
            if (field==region.fields.end()) return {};
            result.push_back(Json::array({"field",index,field->second}));
        }
    } else {
        // Only fully represented scalar/array memory has a value witness.
        // An opaque resource, initialized-byte flag, or symbolic write is
        // not a certificate of unchanged contents.
        if (region.kind==RegionKind::Resource || !cls) return {};
        auto element=region.object_type;
        usize count=1;
        if (!element.pointer_depth && cls->array_element.class_type) {
            element=cls->array_element; count=cls->array_count;
        }
        const auto width=size(element);
        if (const auto* compact=compact_integral_array(state,region)) {
            const auto& run=*compact->integral_array_run;
            if (run.index_step!=1 || run.count!=static_cast<i64>(count) ||
                run.first_index!=static_cast<i64>(count)-1) return {};
            const auto witness=preservation_value(state,*compact);
            if (!witness) return {};
            result.push_back(Json::array({"compact_integral_array",*witness}));
            return result;
        }
        if (!scalar(element) || !width || count>4096 || region.cells.size()!=count) return {};
        for (usize index=0;index<count;++index) {
            const auto cell=region.cells.find(static_cast<i64>(index)* *width);
            if (cell==region.cells.end() || !same_object_type(cell->second.type,element)) return {};
            auto witness=preservation_value(state,cell->second.value);
            if (!witness) return {};
            result.push_back(Json::array({"cell",index,*witness}));
        }
    }
    return result;
}

PreservationSnapshot Engine::capture_preservation(const State& state, Id excluded) const {
    PreservationSnapshot snapshot;
    snapshot.excluded=excluded;
    if (test_diagnostics.slot)
        if (auto found=state.global_slots.find(*test_diagnostics.slot);found!=state.global_slots.end())
            snapshot.diagnostic=found->second;
    snapshot.global_slots=state.global_slots;
    snapshot.native_unknown_global_observer=state.native_unknown_global_observer;
    snapshot.compact_array_unknown_observer=state.compact_array_unknown_observer;
    snapshot.native_abort_observer=state.native_abort_observer;
    snapshot.global_cleanup=state.global_cleanup;
    snapshot.pending_lifetimes=state.pending_relinquish;
    snapshot.native_window_classes=state.native_window_classes;
    for (const auto& [symbol,resource]:state.native_scalar_resources) if (resource.live)
        snapshot.native_scalar_witnesses.emplace(symbol,Json::array({resource.domain.index(),resource.owner_frame,resource.readable,resource.writable}).dump());
    for (const auto& [key,fact] : state.abstract_fields) {
        auto precise = preservation_value(state,fact.value);
        if (precise) precise->push_back(fact.possible_writers);
        snapshot.abstract_witnesses.emplace(key, precise ? std::optional<std::string>(precise->dump()) : std::nullopt);
    }
    for (const auto& [id,region]:state.regions) if (region.alive==Liveness::Live && id!=excluded && id!=snapshot.diagnostic) {
        auto precise=preservation_region(state,region);
        snapshot.witnesses.emplace(id,precise ? std::optional<std::string>(precise->dump()) : std::nullopt);
    }
    return snapshot;
}
void Engine::check_preservation(State& after, const PreservationSnapshot& before, SourceSpan span) {
    std::map<Id,std::string> native_scalar_witnesses;
    for (const auto& [symbol,resource]:after.native_scalar_resources) if (resource.live)
        native_scalar_witnesses.emplace(symbol,Json::array({resource.domain.index(),resource.owner_frame,resource.readable,resource.writable}).dump());
    if (after.native_window_classes!=before.native_window_classes)
        fail(span,"shared harness test changes retained native window-class callback registrations");
    if (native_scalar_witnesses!=before.native_scalar_witnesses)
        fail(span,"shared harness test changes incoming native scalar resource ownership");
    if (after.abstract_fields.size() != before.abstract_witnesses.size())
        fail(span,"shared harness test changes the incoming opaque abstract state");
    for (const auto& [key,witness] : before.abstract_witnesses) {
        const auto found = after.abstract_fields.find(key);
        if (found == after.abstract_fields.end())
            fail(span,"shared harness test loses an incoming abstract field fact");
        auto precise = preservation_value(after,found->second.value);
        if (precise) precise->push_back(found->second.possible_writers);
        if (!witness || !precise || precise->dump() != *witness)
            fail(span,"cannot prove the shared harness test restores its incoming abstract field facts");
    }
    for (const auto& [id,witness]:before.witnesses) {
        auto found=after.regions.find(id);
        if (found==after.regions.end() || found->second.alive!=Liveness::Live || found->second.discarded_range)
            fail(span,"shared harness test ended a pre-existing object's lifetime; a borrowed reference grants no lifetime authority");
    }
    for (const auto& [id,witness]:before.witnesses) {
        const auto ending=preservation_region(after,after.regions.at(id));
        if (!witness || !ending || ending->dump()!=*witness)
            fail(span,"cannot prove the shared harness test restores its incoming observable state");
    }
    if (after.global_slots!=before.global_slots || after.native_unknown_global_observer!=before.native_unknown_global_observer || after.compact_array_unknown_observer!=before.compact_array_unknown_observer || after.native_abort_observer!=before.native_abort_observer ||
        after.global_cleanup.size()!=before.global_cleanup.size() ||
        after.pending_relinquish!=before.pending_lifetimes || after.has_children() || !after.mutexes.empty() || !after.held_mutexes.empty() ||
        !after.pending_mutex_acquires.empty())
        fail(span,"shared harness test changes the incoming global or lifetime obligations");
    for (usize i=0;i<before.global_cleanup.size();++i)
        if (before.global_cleanup[i].slot!=after.global_cleanup[i].slot ||
            before.global_cleanup[i].function!=after.global_cleanup[i].function)
            fail(span,"shared harness test changes the incoming cleanup obligations");
    for (const auto& [id,region]:after.regions)
        if (region.alive==Liveness::Live && id!=before.excluded && id!=before.diagnostic && !before.witnesses.contains(id) && region.kind!=RegionKind::Literal)
            fail(span,"shared harness test leaves a new externally live object or resource");
    after.effects.push_back("shared harness test restores precise incoming values and lifetime identities");
}

namespace {
// Lifetime events are immutable within one execute call, including calls
// interpreting a synthetic checked-record program. Preserve the authored
// vector order at equal positions; an event is never omitted or moved across
// the independent lifetime-end and transition phases.
template<class Event>
class LifetimeEventIndex {
    using Position=std::pair<usize,usize>;
    const std::vector<Event>& source;
    std::vector<const Event*> ordered;

    static Position position(const Event& event) {
        return {event.block?event.block.index():std::numeric_limits<usize>::max(),event.before_instruction};
    }
    const Event& event_at(usize index) const {
        return ordered.empty()?source[index]:*ordered[index];
    }
public:
    explicit LifetimeEventIndex(const std::vector<Event>& events):source(events) {
        // Most generated functions have few or already ordered events. No
        // allocation or copy is needed in that case.
        if (std::is_sorted(source.begin(),source.end(),[](const Event& a,const Event& b) {
            return position(a)<position(b);
        })) return;
        ordered.reserve(source.size());
        for (const auto& event:source) ordered.push_back(&event);
        std::sort(ordered.begin(),ordered.end(),[](const Event* a,const Event* b) {
            const auto left=position(*a),right=position(*b);
            // Both pointers designate elements of the same source vector.
            return left==right?a<b:left<right;
        });
    }

    usize first(Function::BasicBlock::ID block,usize before) const {
        const Position key{block.index(),before};
        usize low=0,high=source.size();
        while (low<high) {
            const auto middle=low+(high-low)/2;
            if (position(event_at(middle))<key) low=middle+1;
            else high=middle;
        }
        return low;
    }

    const Event* match(usize cursor,Function::BasicBlock::ID block,usize before) const {
        if (cursor==source.size()) return nullptr;
        const auto& event=event_at(cursor);
        return event.block==block && event.before_instruction==before?&event:nullptr;
    }
};
}

// Only called for an exact, same-program-point trivial-record destruction
// sequence. Infer an incoming obligation, not ownership of a concrete
// object. The caller's actual execution must still establish independent
// placement and the responsibility bearer through the ordinary evaluator.
std::optional<Id> Engine::infer_independent_record_overlay(State& state,const Value& address,Type type,SourceSpan span) {
    if (!state.infer_requirements || !state.infer_independent_object_end || state.running_program ||
        state.independent_library_globals || state.has_children() || state.child_first_id ||
        !state.mutexes.empty() || !state.held_mutexes.empty() || !state.pending_mutex_acquires.empty() ||
        !state.pending_relinquish.empty() || !state.borrowed_native_regions.empty() ||
        !state.native_scalar_resources.empty() || !state.abstract_fields.empty() ||
        !state.loop_read_bounds.empty() || scalar_partition_probe_depth || retry_trace ||
        independent_object_inference_probe_depth ||
        std::any_of(call_stack.begin(),call_stack.end(),[&](Function::ID id) {
            const auto* active=program.find(id);
            return !active || active->external || active->abstract_contract || active->native_extern || !active->function_abi.empty();
        }) ||
        address.address.kind!=AddressKind::Region || address.address.sum_member ||
        address.address.offset_symbol || !address.address.offset.exact() || address.address.offset.low!=0 ||
        // Lowered *mut_pointer is a mutable reference designation; the
        // lowerer transfers its mutability bit into reference_access=2.
        // Neither a readonly reference nor an ordinary immutable pointer
        // grants destruction authority.
        address.type.pointer_depth!=1 ||
        !(address.type.reference_access==2 || (!address.type.reference_access && address.type.mutable_pointee())))
        return {};
    const auto raw_id=address.address.region;
    auto& raw=state.regions.at(raw_id);
    const auto* cls=program.find(type.class_type);
    const auto width=size(type),alignment=native_alignment(type);
    if (!cls || !record(type) || cls->fields.size()>16 || !width || *width<=0 || !alignment || *alignment<=0 ||
        raw.kind!=RegionKind::Parameter || !raw.parameter || raw.parent || raw.backing ||
        raw.placement_object || raw.occupant || raw.read_only || raw.storage_ended ||
        raw.discarded_range || raw.foreign_consumed || raw.native_exposed || raw.borrowed_value ||
        raw.native_module_lease || raw.requires_explicit_backing || raw.declared_bytes ||
        raw.has_objects() || !raw.object_regions.empty() || !raw.ended_objects.empty() ||
        !raw.scalar_lifetimes.empty() || raw.retired_typed_prefix || raw.class_range_known ||
        !raw.cells.empty() || !raw.symbolic_cells.empty() || raw.initialized_all ||
        !raw.initialized_ranges.empty() || raw.alive==Liveness::Dead || raw.nullness==Nullness::Null ||
        state.inferred_array_subobject(raw_id) || !same_object_type(raw.object_type,type) ||
        cls->untagged_union || cls->result_type || cls->array_element.class_type || !cls->virtual_slots.empty() ||
        !std::all_of(cls->fields.begin(),cls->fields.end(),[&](const auto& field) {
            return scalar(field.type) && !field.type.reference_access;
        })) return {};
    // All already-materialized fields must still be the original complete
    // scalar members. Inference cannot resurrect an explicitly ended member
    // or an object/lease/native alias created within this function.
    for (const auto& [slot,id]:raw.fields) {
        if (slot>=cls->fields.size()) return {};
        const auto& member=state.regions.at(id);
        if (member.kind!=RegionKind::Parameter || member.parameter!=raw.parameter || member.parent!=raw_id ||
            !same_object_type(member.object_type,cls->fields[slot].type) || member.backing ||
            member.placement_object || member.occupant || member.alive==Liveness::Dead ||
            member.discarded_range || member.storage_ended || member.foreign_consumed || member.read_only ||
            member.native_exposed || member.borrowed_value || member.native_module_lease ||
            member.requires_explicit_backing || member.declared_bytes || member.has_objects() ||
            !member.object_regions.empty() || !member.ended_objects.empty() ||
            !member.fields.empty() || state.pending_relinquish.contains(id))
            fail(span,"independent object destruction requires every original member lifetime to remain occupied");
    }
    // Establish only an incoming typed lifetime, including any disjointness
    // obligation caused by an earlier release of a distinct symbolic input.
    access(state,address,type,true,span);
    thread_access(state,raw_id,true,span,true);
    if (raw.alive!=Liveness::Live || raw.nullness!=Nullness::NonNull ||
        !covered(state,raw,address.address,*width) || !raw.alignment || *raw.alignment<*alignment)
        fail(span,"independent complete-object destruction lacks its exact aligned backing extent");
    const auto requirement=describe_region(state,raw_id)+" requires an independently placement-constructed complete '"+
        std::string(identifiers.find(cls->name))+"' object at its backing base with exclusive destruction responsibility";
    state.require(requirement,span);
    const auto parameter=*raw.parameter;
    const auto parameter_path=raw.parameter_path;
    for (usize slot=0;slot<cls->fields.size();++slot) {
        const auto member_value=field_address(state,address,type,slot,span);
        const auto member_id=member_value.address.region;
        auto& member=state.regions.at(member_id);
        if (member.alive==Liveness::Dead || member.discarded_range || member.storage_ended ||
            member.foreign_consumed || member.read_only || member.declared_bytes || member.has_objects())
            fail(span,"independent destruction cannot assume an already ended member lifetime");
        thread_access(state,member_id,true,span,true);
        for (auto killed:member.possible_releases) if (!state.disjoint.contains(pair(member_id,killed))) {
            state.require("distinct allocation identities: "+describe_region(state,killed)+" and "+
                describe_region(state,member_id),span);
            state.disjoint.insert(pair(member_id,killed));
        }
        // Destruction of a trivial member requires occupancy, not a read
        // of an invented initialized value. Preserve every existing cell.
        state.require(describe_region(state,member_id)+" requires its live occupied complete scalar member",span);
        member.alive=Liveness::Live;member.nullness=Nullness::NonNull;
    }
    const auto overlay_id=state.fresh();
    Region overlay=raw;
    overlay.kind=RegionKind::Stack;overlay.parameter_typed_lifetime=false;
    overlay.family.clear();overlay.storage_frame={};
    overlay.backing=raw_id;overlay.backing_offset=0;overlay.placement_object=true;
    overlay.extent=Interval::constant(*width);overlay.alignment=alignment;
    overlay.possible_releases.clear();
    // Existing field aliases keep their exact IDs and values. The incoming
    // argument keeps its raw storage identity, which can later be released.
    for (const auto& [slot,id]:overlay.fields) state.regions.at(id).parent=overlay_id;
    raw.fields.clear();raw.object_type={};raw.parameter_typed_lifetime=false;
    raw.object_regions.emplace(0,overlay_id);raw.objects.emplace(0,type);
    state.regions.emplace(overlay_id,std::move(overlay));
    state.inferred_independent_object_ends.emplace(overlay_id,
        State::InferredIndependentObjectEnd{parameter,parameter_path,type,raw_id,span,false});
    return overlay_id;
}

std::vector<Outcome> Engine::execute(const Function& fn, State state, Frame frame, Function::BasicBlock::ID block_id, usize begin, ProgressProbe* progress_probe) {
    // Explore intra-function alternatives depth first on an explicit work
    // list. Branches and multi-result calls are not C++ recursion: thousands
    // of proof paths can otherwise exhaust the finite native thread stack
    // before the verifier's own exploration budget is reached.
    struct Resume {
        OutcomeState path;
        Frame frame;
        Function::BasicBlock::ID block;
        usize begin;
        const I* completed_call{};
        Value call_result{};
    };
    std::vector<std::variant<Resume,Outcome>> pending;
    std::vector<Outcome> completed;
    SuspendedStateStorage suspended(identifiers.find(fn.name));
    const auto queue_resume=[&](Resume value) {
        suspended.pack(value.path,pending.size()+completed.size());
        pending.emplace_back(std::move(value));
    };
    const auto queue_outcome=[&](Outcome value) {
        suspended.pack(value.path,pending.size()+completed.size());
        pending.emplace_back(std::move(value));
    };
    const auto complete_outcome=[&](Outcome value) {
        suspended.pack(value.path,pending.size()+completed.size());
        completed.push_back(std::move(value));
    };
    const auto* state_trace_filter=std::getenv("CRUCIBLE_PROOF_STATE_TRACE");
    const auto state_trace_name=identifiers.find(fn.name);
    const bool state_trace=state_trace_filter && *state_trace_filter &&
        (std::string_view(state_trace_filter)=="1" || state_trace_name.find(state_trace_filter)!=std::string_view::npos);
    enum class ScopedIo { ConsoleWrite, FileWrite, ConsoleMode, FileMode };
    // These are the four synchronous system ABI operations admitted by the
    // explicit provider claim, not a generic promise about null OVERLAPPED
    // arguments. Recheck the original arguments and their actual semantic
    // requirements both when the claim is reached and at self-observation.
    const auto require_scoped_synchronous_io=[&](State& path,Frame& current,const std::vector<Value>& actual,SourceSpan span) {
        if (program.target_triple.find("windows")==std::string::npos)
            fail(span,"scoped synchronous I/O is only available for the Windows target");
        auto name=identifiers.find(fn.name);
        if (const auto sep=name.rfind("::");sep!=std::string_view::npos) name.remove_prefix(sep+2);
        if (!fn.external || !fn.abstract_contract || fn.function_abi!="\"system\"" || fn.c_variadic ||
            fn.dynamic_import || (!fn.native_symbol.empty() && fn.native_symbol!=name) ||
            current.abstract_observation || actual.size()!=fn.parameters.size() ||
            actual.size()!=current.abstract_native_arguments.size() ||
            fn.return_type.pointer_depth || fn.return_type.reference_access || builtin(fn.return_type)!=K::kw_i32)
            fail(span,"scoped synchronous I/O requires its exact Windows system ABI observation");
        for (usize index=0;index<actual.size();++index) {
            const auto& original=current.abstract_native_arguments[index];
            if (actual[index].type!=original.type || actual[index].type!=fn.parameters[index].type ||
                !actual[index].symbol || actual[index].symbol!=original.symbol)
                fail(span,"scoped synchronous I/O must use its actual checked original native arguments");
        }
        const auto scalar_is=[&](usize index,K kind) {
            const auto type=actual[index].type;
            return !type.pointer_depth && !type.reference_access && builtin(type)==kind;
        };
        const auto pointer_is=[&](usize index,K kind,bool writable) {
            auto type=actual[index].type;
            if (type.pointer_depth!=1 || type.reference_access || type.mutable_pointee()!=writable) return false;
            type.remove_pointers();return builtin(type)==kind;
        };
        const auto exact=[&](usize index,i64 value) {
            return path.interval(actual[index]).exact() && path.interval(actual[index]).low==value;
        };
        const auto output_count=[&](usize index) {
            if (!pointer_is(index,K::kw_u32,true) || !current.abstract_count_outputs.contains(actual[index].symbol))
                fail(span,"scoped synchronous I/O requires its checked original count/mode output");
            require_output_count(path,actual[index],span);
        };
        const auto handle_use=[&] {
            Value allow_borrowed;allow_borrowed.range=Interval::constant(1);
            native_opaque_use(path,current,actual[0],&allow_borrowed,core::Intrinsic::AbstractRequireHandleUse,span);
        };
        if (actual.empty() || !pointer_is(0,K::kw_void,true))
            fail(span,"scoped synchronous I/O requires its exact opaque HANDLE input");
        if ((name=="WriteConsoleA" || name=="WriteFile") && actual.size()==5) {
            if (!pointer_is(1,K::kw_void,false) || !scalar_is(2,K::kw_u32) ||
                !pointer_is(4,K::kw_void,true) || path.observed_address_kind(actual[4].address)!=AddressKind::Null ||
                !current.abstract_byte_read_inputs.contains({actual[1].symbol,actual[2].symbol}))
                fail(span,"scoped synchronous write requires its checked read range and null reserved/overlapped argument");
            if (name=="WriteFile")
                native_synchronous_handle(path,current,actual[0],core::Intrinsic::AbstractRequireSynchronousHandle,span);
            else handle_use();
            output_count(3);
            require_read_bytes(path,actual[1],actual[2],span);
            return name=="WriteFile"?ScopedIo::FileWrite:ScopedIo::ConsoleWrite;
        }
        if (name=="GetConsoleMode" && actual.size()==2) {
            handle_use();output_count(1);
            return ScopedIo::ConsoleMode;
        }
        if (name=="NtQueryInformationFile" && actual.size()==5) {
            if (!scalar_is(3,K::kw_u32) || !scalar_is(4,K::kw_u32) || !exact(3,4) || !exact(4,16))
                fail(span,"scoped native file-mode query requires exact FileModeInformation and four-byte output");
            auto status=actual[1].type;
            if (status.pointer_depth!=1 || status.reference_access || !status.mutable_pointee())
                fail(span,"scoped native file-mode query requires its actual IO_STATUS_BLOCK pointer");
            status.remove_pointers();
            const auto* cls=program.find(status.class_type);
            const auto pointer_size=static_cast<i64>(program.target_layout.pointer_size);
            if (!cls || !record(status) || cls->fields.size()!=2 ||
                cls->fields[0].type.pointer_depth || cls->fields[0].type.reference_access || builtin(cls->fields[0].type)!=K::kw_i32 ||
                cls->fields[1].type.pointer_depth || cls->fields[1].type.reference_access || builtin(cls->fields[1].type)!=K::kw_usize ||
                native_size(status)!=2*pointer_size || native_alignment(status)!=pointer_size)
                fail(span,"scoped native file-mode query requires exact IO_STATUS_BLOCK layout");
            handle_use();output_count(2);
            observe_native_output(path,actual[1],std::nullopt,span);
            require_native_disjoint(path,actual[1],actual[2],span);
            // FileInformation queries are always synchronous, even when
            // the handle itself is asynchronous. This does not establish a
            // synchronous handle capability: the actual successful mode
            // observation and FILE_SYNCHRONOUS_IO flags do that separately.
            return ScopedIo::FileMode;
        }
        fail(span,"the scoped synchronous I/O claim is unsupported for this native function");
    };
    const LifetimeEventIndex lifetime_ends(fn.lifetime_ends);
    const LifetimeEventIndex lifetime_transitions(fn.lifetime_transitions);
    // Exact bounded traversal is needed when individual concrete values
    // have different effects (e.g. distinct initializer elements).
    // No proof State or source-call result is summarized here. A rank
    // only licenses continued ordinary execution of a finite natural
    // loop under the unchanged global step/path/cancellation budgets.
    // Cache only immutable control-flow shape for this exact Function.
    // Visit limits apply to an activation, not to the total number of
    // times a closed inner loop is called by its enclosing loop.  Only a
    // single-entry, single-exit loop with acyclic body can retire its
    // counters after the ordinary checker observes the actual false guard.
    // No State, step/path budget, or enclosing loop counter is reset.
    std::map<usize,std::optional<std::vector<usize>>> closed_loop_bodies;
    const auto closed_loop_body=[&](usize header)->const std::vector<usize>* {
        auto [memo,inserted]=closed_loop_bodies.try_emplace(header);
        if (!inserted) return memo->second?&*memo->second:nullptr;
        const auto count=fn.blocks.size();
        const auto valid=[&](auto id){return id && id.index()<count;};
        const auto& head=fn.blocks.at(header).terminator;
        if (head.kind!=Term::Kind::ConditionalBranch || !valid(head.target) || !valid(head.alternate_target)) return nullptr;
        const auto first=head.target.index(),outside=head.alternate_target.index();
        if (first==header || outside==header || first==outside) return nullptr;
        std::vector<std::vector<usize>> forward(count),reverse(count);
        for (usize index=0;index<count;++index) {
            const auto& term=fn.blocks[index].terminator;
            const auto link=[&](auto target) {
                if (!valid(target)) return false;
                forward[index].push_back(target.index());reverse[target.index()].push_back(index);
                return true;
            };
            if ((term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) && !link(term.target)) return nullptr;
            if (term.kind==Term::Kind::ConditionalBranch && !link(term.alternate_target)) return nullptr;
        }
        std::set<usize> members{first};std::vector<usize> work{first};
        while (!work.empty()) {
            const auto next=work.back();work.pop_back();
            // Every body path must return to the header. The false edge
            // is the only exit (and must not be a body member).
            if (next==outside || forward[next].empty()) return nullptr;
            for (auto successor:forward[next]) if (successor!=header && members.insert(successor).second) work.push_back(successor);
        }
        std::map<usize,usize> indegree;
        for (auto node:members) {
            usize degree=0;
            for (auto pred:reverse[node]) {
                if (pred==header) continue;
                if (!members.contains(pred)) return nullptr;
                ++degree;
            }
            indegree.emplace(node,degree);if (!degree) work.push_back(node);
        }
        usize acyclic=0;
        while (!work.empty()) {
            const auto node=work.back();work.pop_back();++acyclic;
            for (auto successor:forward[node]) if (members.contains(successor) && !--indegree.at(successor)) work.push_back(successor);
        }
        if (acyclic!=members.size()) return nullptr;
        memo->second=std::vector<usize>(members.begin(),members.end());return &*memo->second;
    };
    std::map<usize,std::optional<std::vector<usize>>> exact_loop_bodies;
    const auto exact_loop_body=[&](usize header)->const std::vector<usize>* {
        auto [memo,inserted]=exact_loop_bodies.try_emplace(header);
        if (!inserted) return memo->second?&*memo->second:nullptr;
        const auto& head=fn.blocks.at(header);
        if (head.terminator.kind!=Term::Kind::ConditionalBranch || head.instructions.empty()) return nullptr;
        const auto& cmp=head.instructions.back();
        if (cmp.kind!=I::Kind::Binary || (cmp.operation!=K::punc_lchevron && cmp.operation!=K::punc_rchevron) ||
            cmp.result!=head.terminator.condition || cmp.arguments.size()!=2 ||
            cmp.operand_type.pointer_depth || cmp.operand_type.reference_access ||
            !integer_width(builtin(cmp.operand_type),program.target_layout.pointer_size) ||
            signed_integer_kind(builtin(cmp.operand_type))) return nullptr;
        const auto count=fn.blocks.size();
        const auto valid=[&](auto id){return id && id.index()<count;};
        if (!valid(head.terminator.target) || !valid(head.terminator.alternate_target)) return nullptr;
        const auto first=head.terminator.target.index(),outside=head.terminator.alternate_target.index();
        if (first==header || outside==header || first==outside) return nullptr;
        std::vector<std::vector<usize>> forward(count),reverse(count);
        for (usize index=0;index<count;++index) {
            const auto& term=fn.blocks[index].terminator;
            const auto link=[&](auto target) {
                if (!valid(target)) return false;
                forward[index].push_back(target.index());reverse[target.index()].push_back(index);
                return true;
            };
            if ((term.kind==Term::Kind::Branch || term.kind==Term::Kind::ConditionalBranch) && !link(term.target))
                return nullptr;
            if (term.kind==Term::Kind::ConditionalBranch && !link(term.alternate_target)) return nullptr;
        }
        // Select only the true successor's region that can reach the
        // actual header again. An enclosing/reentering loop or outside
        // entry is not admitted for visit accounting.
        std::set<usize> returns{header};std::vector<usize> work{header};
        while (!work.empty()) {
            const auto next=work.back();work.pop_back();
            for (auto pred:reverse[next]) if (returns.insert(pred).second) work.push_back(pred);
        }
        if (!returns.contains(first) || returns.contains(outside)) return nullptr;
        std::set<usize> members{first};work.push_back(first);
        while (!work.empty()) {
            const auto next=work.back();work.pop_back();
            for (auto successor:forward[next]) if (successor!=header && returns.contains(successor) &&
                members.insert(successor).second) work.push_back(successor);
        }
        // Every recurrent node must have only an outer-header or body
        // predecessor. A side-entry could otherwise evade its visit cap.
        for (auto node:members) for (auto pred:reverse[node])
            if (pred!=header && !members.contains(pred)) return nullptr;
        // Contract only independently verified closed, acyclic-body inner
        // loops, retaining each inner header as a DAG node. The exact
        // outer rank does not license resetting any inner counter. Each
        // inner proof still executes normally and retires its own counts
        // only after its actual exact false guard. Unsupported cyclic or
        // overlapping regions are rejected by the remaining DAG check.
        std::set<usize> inner_headers,inner_members;
        for (auto node:members) {
            const auto* nested=closed_loop_body(node);
            if (!nested || !std::all_of(nested->begin(),nested->end(),[&](usize member){return members.contains(member);})) continue;
            if (inner_headers.contains(node) || inner_members.contains(node)) return nullptr;
            for (auto member:*nested)
                if (inner_headers.contains(member) || !inner_members.insert(member).second) return nullptr;
            inner_headers.insert(node);
        }
        std::set<usize> spine;
        for (auto node:members) if (!inner_members.contains(node)) spine.insert(node);
        std::map<usize,usize> indegree;
        for (auto node:spine) {
            usize degree=0;
            for (auto pred:reverse[node]) if (spine.contains(pred)) ++degree;
            indegree.emplace(node,degree);if (!degree) work.push_back(node);
        }
        usize acyclic=0;
        while (!work.empty()) {
            const auto node=work.back();work.pop_back();++acyclic;
            for (auto successor:forward[node]) if (spine.contains(successor) && !--indegree.at(successor)) work.push_back(successor);
        }
        if (acyclic!=spine.size()) return nullptr;
        // Leave every nested cyclic member/header untouched, even when
        // this exact outer backedge proves another finite iteration.
        std::vector<usize> resettable;
        for (auto node:spine) if (!inner_headers.contains(node)) resettable.push_back(node);
        memo->second=std::move(resettable);return &*memo->second;
    };
    const auto exact_rank_context=[&](const State& path) {
        return !path.infer_requirements && !fn.abstract_contract && !receiver_trace && !retry_trace &&
            !scalar_partition_probe_depth && !optional_source_inference;
    };
    for (;;) {
        { // End the current path scope before resuming another one.
        budget(fn.span);
        if (!block_id || block_id.index() >= fn.blocks.size()) fail(fn.span,"invalid state transition target");
        if (begin == 0) {
            if (state_trace && (steps>=state_trace_next_step || (steps<1024 && state_trace_next_step>steps+1024))) {
                state_trace_next_step=steps+1024;
                usize dead=0,live=0,cells=0,fields=0;
                for (const auto& [id,region]:state.regions) {
                    dead+=region.alive==Liveness::Dead;live+=region.alive==Liveness::Live;
                    cells+=region.cells.size()+region.symbolic_cells.size();fields+=region.fields.size();
                }
                const auto estimate=state.regions.size()*sizeof(Region)+state.symbols.size()*sizeof(Value)+
                    cells*sizeof(Cell)+state.intervals.size()*sizeof(Interval);
                std::fprintf(stderr,"PROOF_STATE_TRACE function=%.*s block=%zu steps=%zu paths=%zu depth=%zu regions=%zu live=%zu dead=%zu cells=%zu fields=%zu symbols=%zu intervals=%zu order=%zu disjoint=%zu offsets=%zu expressions=%zu frame_values=%zu pending=%zu completed=%zu lower_bytes=%zu projected_regions=%zu projected_symbols=%zu\n",
                    static_cast<int>(state_trace_name.size()),state_trace_name.data(),block_id.index(),steps,paths,call_stack.size(),
                    state.regions.size(),live,dead,cells,fields,state.symbols.size(),state.intervals.size(),
                    state.less_equal.size()+state.strict_less.size(),state.disjoint.size(),state.pointer_offsets.size(),
                    state.integer_expression_values.size(),frame.values.size(),pending.size(),completed.size(),estimate,projected_regions,projected_symbols);
            }
            if (progress_probe && block_id==progress_probe->header) {
                if (progress_probe->entered) {
                    progress_probe->backedges.push_back({std::move(state),std::move(frame),block_id});
                    goto next_path;
                }
                progress_probe->entered=true;
            }
            // Speculative induction may copy an independent source state.
            // Do not infer a new ownership capability inside a discarded
            // representative or a summary that cannot carry its effects.
            ++independent_object_inference_probe_depth;
            struct EndProbe { usize& depth;~EndProbe(){--depth;} } end_probe{independent_object_inference_probe_depth};
            const auto visits=++frame.visits[block_id.index()];
            const auto progress=frame.exact_loop_rank.find(block_id.index());
            const bool exact_continuation=visits>64 && exact_rank_context(state) &&
                progress!=frame.exact_loop_rank.end() && progress->second.has_value() &&
                exact_loop_body(block_id.index());
            if (receiver_trace && visits>1)
                fail(fn.span,"receiver induction requires one acyclic actual source-call step");
            // In an inferred function with many possible early returns,
            // attempt a symbolic-bound induction before unrolling all 64
            // iterations. Exact-bound and closed caller states retain the
            // original exploration threshold.
            const bool early=(state.infer_requirements || !state.loop_read_bounds.empty()) && (visits==4 || visits==16 || visits==32) && paths>=2;
            const bool recursive_arithmetic=visits==1 && fn.blocks.at(block_id.index()).terminator.kind==Term::Kind::ConditionalBranch && !active_invocations.empty() &&
                active_invocations.back().function==fn.id && active_invocations.back().ranking_parameter.has_value();
            const auto& candidate_header=fn.blocks.at(block_id.index());
            const auto possible_class_range=[&] {
                if (candidate_header.terminator.kind!=Term::Kind::ConditionalBranch ||
                    !candidate_header.terminator.target || candidate_header.instructions.empty() ||
                    candidate_header.instructions.back().kind!=I::Kind::Binary ||
                    (candidate_header.instructions.back().operation!=K::punc_rchevron &&
                     candidate_header.instructions.back().operation!=K::punc_lchevron)) return false;
                const auto body_id=candidate_header.terminator.target;
                const auto& body=fn.blocks.at(body_id.index());
                if (body.terminator.kind!=Term::Kind::Branch) return false;
                const auto latch=body.terminator.target==block_id?Function::BasicBlock::ID{}:body.terminator.target;
                if (latch && (fn.blocks.at(latch.index()).terminator.kind!=Term::Kind::Branch ||
                    fn.blocks.at(latch.index()).terminator.target!=block_id)) return false;
                const auto iteration=[&](auto id){return id==body_id || (latch && id==latch);};
                return std::any_of(fn.lifetime_transitions.begin(),fn.lifetime_transitions.end(),[&](const auto& event) {
                    return iteration(event.block) && !event.count &&
                        ((event.begin && (record(event.type) || event.type.pointer_depth)) ||
                            (event.begin && candidate_header.instructions.back().operation==K::punc_lchevron &&
                                !latch && !event.type.pointer_depth && !event.type.reference_access &&
                                builtin(event.type)!=K::kw_u08 && builtin(event.type)!=K::kw_bool &&
                                integer_width(builtin(event.type),program.target_layout.pointer_size)) ||
                            (!event.begin && candidate_header.instructions.back().operation==K::punc_rchevron &&
                                !event.type.pointer_depth && !event.type.reference_access &&
                                integer_width(builtin(event.type),program.target_layout.pointer_size)));
                }) || std::any_of(fn.lifetime_ends.begin(),fn.lifetime_ends.end(),[&](const auto& event) {
                    return iteration(event.block) && event.kind==Function::LifetimeEnd::Kind::IndirectRelinquish;
                });
            };
            if (state.native_window_classes.empty() && (visits==1 || visits==16 || visits>64) &&
                summarize_affine_indexed_array_loop(fn,state,frame,block_id)) continue;
            if (state.native_window_classes.empty() && (visits==1 || visits==16 || visits>64) && possible_class_range()) {
                std::vector<LoopExit> class_exits;
                if (summarize_integral_suffix_loop(fn,state,frame,block_id,class_exits) ||
                    summarize_class_relocation_loop(fn,state,frame,block_id,class_exits) ||
                    summarize_class_lifetime_loop(fn,state,frame,block_id,class_exits)) {
                    for (auto at=class_exits.rbegin();at!=class_exits.rend();++at) {
                        ++paths;
                        queue_resume(Resume{std::move(at->state),std::move(at->frame),at->block,0});
                    }
                    continue;
                }
            }
            if (!progress_probe && !progress_probe_depth && visits==2) {
                std::vector<Outcome> progress_outcomes;
                if (summarize_actual_progress_loop(fn,state,frame,block_id,progress_outcomes)) {
                    for (auto& outcome:progress_outcomes) complete_outcome(std::move(outcome));
                    goto next_path;
                }
            }
            if (state.native_window_classes.empty() && (visits==4 || visits>64) && !retry_trace) {
                std::vector<Outcome> retry_terminations;
                if (summarize_readonly_retry_loop(fn,state,frame,block_id,retry_terminations)) {
                    for (auto& outcome:retry_terminations) complete_outcome(std::move(outcome));
                    continue;
                }
            }
            // Short exact-bounded equality scans otherwise fork one mismatch
            // per byte before the generic loop threshold. Prove the same
            // source-readonly slice at the first header when possible, so
            // byte zero is not a separate failure outcome. The second-header
            // slice and ordinary short-circuit execution remain fallbacks.
            if ((visits==2 || (visits==1 && !std::getenv("CRUCIBLE_DISABLE_READONLY_EQUALITY_FIRST_HEADER"))) &&
                !progress_probe && !progress_probe_depth && !receiver_trace && !retry_trace &&
                !scalar_partition_probe_depth && !optional_source_inference && independent_object_inference_probe_depth==1 &&
                !std::getenv("CRUCIBLE_DISABLE_READONLY_EQUALITY_INDUCTION") && exact_rank_context(state) && state.running_program &&
                state.native_window_classes.empty() && !fn.external && !fn.abstract_contract && !fn.native_extern && !fn.inline_imported &&
                fn.function_abi.empty() && !fn.return_type.pointer_depth && !fn.return_type.reference_access && builtin(fn.return_type)==K::kw_bool &&
                candidate_header.terminator.kind==Term::Kind::ConditionalBranch && !candidate_header.instructions.empty() &&
                candidate_header.instructions.back().kind==I::Kind::Binary && candidate_header.instructions.back().operation==K::punc_lchevron) {
                std::vector<LoopExit> equality_exits;
                if (summarize_scalar_loop(fn,state,frame,block_id,equality_exits,false,false,false,nullptr,true)) {
                    for (auto at=equality_exits.rbegin();at!=equality_exits.rend();++at) {
                        ++paths;
                        queue_resume(Resume{std::move(at->state),std::move(at->frame),at->block,0});
                    }
                    continue;
                }
            }
            if (early || recursive_arithmetic || (visits>64 && !exact_continuation)) {
                std::vector<LoopExit> loop_exits;
                bool attempted_fill=false;
                if (state.native_window_classes.empty() &&
                    (summarize_scalar_loop(fn,state,frame,block_id,loop_exits,early,recursive_arithmetic,true,&attempted_fill) ||
                     (attempted_fill && summarize_scalar_loop(fn,state,frame,block_id,loop_exits,early,recursive_arithmetic,false)))) {
                    for (auto at=loop_exits.rbegin();at!=loop_exits.rend();++at) {
                        ++paths;
                        queue_resume(Resume{std::move(at->state),std::move(at->frame),at->block,0});
                    }
                    continue;
                }
                if (visits>64) {
                    // Report the repeated control-flow edge, not the enclosing
                    // function declaration. A function may contain many loops
                    // with different invariants and side-effect requirements.
                    const auto loop_span=candidate_header.terminator.span.file?
                        candidate_header.terminator.span:fn.span;
                    fail(loop_span,"loop did not converge within bounded exploration; an inductive invariant is required");
                }
            }
        }
        const auto& block = fn.blocks.at(block_id.index());
        // Each resumed path starts at its exact IR position. The cursors
        // advance only through events at the visited instruction; branch
        // replay and call resumption reconstruct them via lower bound.
        auto end_cursor=lifetime_ends.first(block_id,begin);
        auto transition_cursor=lifetime_transitions.first(block_id,begin);
        for (usize index = begin; index <= block.instructions.size(); ++index) {
            budget(fn.span);
            for (;const auto* endpoint=lifetime_ends.match(end_cursor,block_id,index);++end_cursor) {
                const auto& event=*endpoint;
                using End=Function::LifetimeEnd::Kind;
                if (receiver_trace && event.kind!=End::Scope && event.kind!=End::ConditionalScope)
                    fail(event.span,"receiver induction cannot change existing object lifetimes");
                const auto span=event.span.file?event.span:fn.span;
                if (!event.address || event.kind==End::Unsupported || (event.relocation_destination && event.kind!=End::SumPayloadEnd && event.kind!=End::ReplaceLocal && event.kind!=End::TransferTemporary)) fail(span,
                    "physical relocation, explicit destruction or placement construction needs an object-lifetime transition proof");
                if (event.kind==End::ConditionalScope) {
                    // This endpoint belongs to compiler-materialized trivial
                    // temporaries or initializer-list storage. Its allocation
                    // may have been skipped or ended on a previous iteration.
                    const auto previous=frame.values.find(event.address.index());
                    if (previous==frame.values.end()) continue;
                    const auto& address=previous->second.address;
                    if (address.kind!=AddressKind::Region || address.sum_member || address.offset_symbol ||
                        !address.offset.exact() || address.offset.low!=0)
                        fail(span,"temporary cleanup lacks complete-object storage provenance");
                    const auto& temporary=state.regions.at(address.region);
                    const auto* cls=program.find(temporary.object_type.class_type);
                    const bool list_storage=cls && !temporary.object_type.pointer_depth &&
                        (cls->initializer_list_element.class_type || cls->array_element.class_type);
                    if (temporary.kind!=RegionKind::Stack || temporary.storage_frame!=frame.id ||
                        temporary.parent || temporary.backing || (!scalar(temporary.object_type) && !list_storage))
                        fail(span,"conditional temporary cleanup requires its own materialized stack storage");
                    // The view does not own its referents. Check any actual
                    // subobject debts recursively before ending list backing.
                    if (list_storage) {
                        const auto verify_cleanup=[&](auto&& self,Id id)->void {
                            const auto& region=state.regions.at(id);
                            if (region.declared_bytes || region.has_objects() ||
                                (region.placement_object && region.alive==Liveness::Live) ||
                                state.pending_relinquish.contains(id) ||
                                (region.occupant && state.regions.at(region.occupant).alive==Liveness::Live))
                                undestroyed(span,state,id,"temporary storage ends with a construction obligation outstanding");
                            for (const auto& [slot,child]:region.fields) self(self,child);
                        };
                        verify_cleanup(verify_cleanup,address.region);
                    }
                    if (temporary.storage_ended) continue;
                }
                auto address = lookup(frame,event.address);
                check_scalar_lifetime(state,address,span);
                const bool destroying_payload=event.kind==End::CheckDestroy && address.address.sum_member.has_value();
                if (event.kind==End::SumPayloadRelinquish || destroying_payload) {
                    const auto& designation=address.address;
                    if (designation.kind!=AddressKind::Region || !designation.sum_member || !*designation.sum_member ||
                        designation.offset_symbol || !designation.offset.exact() || designation.offset.low!=0)
                        fail(span,"lifetime transition requires the active owned tagged-union payload");
                    const auto owner=designation.region;
                    thread_access(state,owner,true,span,true);
                    auto& parent=state.regions.at(owner);
                    const auto* sum_type=program.find(parent.object_type.class_type);
                    if ((parent.kind!=RegionKind::Stack && !(destroying_payload && parent.kind==RegionKind::Global)) ||
                        (!destroying_payload && (parent.parent || parent.owner_frame!=frame.id)) ||
                        parent.alive!=Liveness::Live || parent.read_only || parent.sum_generation!=designation.sum_generation ||
                        !parent.cells.contains(0) || !sum_type || !sum_type->result_type || sum_type->failure_transport)
                        fail(span,"lifetime transition requires the active payload of a live responsibility-bearing tagged union");
                    const auto& sum=parent.cells.at(0).value;
                    if (!sum.alternative || *sum.alternative+1!=*designation.sum_member ||
                        *sum.alternative>=sum_type->result_alternatives.size() || !address.type.pointer_depth)
                        fail(span,"tagged-union payload is inactive");
                    auto type=address.type;type.remove_pointers();type.reference_access=0;
                    const auto width=size(type);
                    const bool simple=generated_sum_payload_record(type);
                    if (!width || (!simple && !(destroying_payload && record(type))) ||
                        !same_object_type(sum_type->result_alternatives[*sum.alternative],type))
                        fail(span,"tagged-union payload lifetime transition needs a supported complete value");
                    Id id{};
                    if (const auto at=parent.fields.find(*designation.sum_member);at!=parent.fields.end()) {
                        id=at->second;
                        const auto& child=state.regions.at(id);
                        if (child.alive!=Liveness::Live || child.parent!=owner || child.read_only ||
                            !same_object_type(child.object_type,type) || state.pending_relinquish.contains(id))
                            fail(span,"tagged-union payload already ended or transferred");
                        address.address={AddressKind::Region,id,{0,0}};
                    } else {
                        if (!sum.payload || !same_object_type(sum.payload->type,type))
                            fail(span,"tagged-union payload has no initialized value or live subobject");
                        id=state.fresh();
                        Region payload;payload.kind=parent.kind;payload.alive=Liveness::Live;payload.nullness=Nullness::NonNull;
                        payload.parent=owner;payload.owner_frame=parent.owner_frame;payload.object_type=type;
                        payload.extent=Interval::constant(*width);payload.alignment=native_alignment(type);
                        state.regions.emplace(id,std::move(payload));
                        parent.fields.emplace(*designation.sum_member,id);
                        address.address={AddressKind::Region,id,{0,0}};
                        store(state,address,*sum.payload,type,span);
                    }
                    if (!destroying_payload && !state.pending_relinquish.emplace(id,frame.id).second)
                        fail(span,"payload relocation was already started");
                    // The compiler's lifetime operand carries the actual
                    // subobject identity for destruction or relocation.
                    // Tagged aliases retain their generation and resolve
                    // to that same subobject until its endpoint.
                    assign(frame,event.address,state.remember(std::move(address)));
                    continue;
                }
                if (address.type.pointer_depth) {
                    auto type=address.type;type.remove_pointers();type.reference_access=0;
                    address=resolve_designation(state,address,type);
                    // The only symbolic complete-object authority inferred
                    // here is a trivial, immediate explicit destruction.
                    // Consuming calls, abandon, custom destructors and
                    // interleaved instructions still require concrete state.
                    if (event.kind==End::IndirectRelinquish && state.infer_independent_object_end &&
                        record(type) && !event.member_index && address.address.kind==AddressKind::Region &&
                        state.regions.at(address.address.region).kind==RegionKind::Parameter) {
                        const auto* cls=program.find(type.class_type);
                        const auto same_point=[&](usize step,End kind,usize member=0) {
                            const auto* next=lifetime_ends.match(end_cursor+step,block_id,index);
                            return next && next->address==event.address && next->kind==kind && next->member_index==member;
                        };
                        bool exact=cls && cls->fields.size()<=16 && same_point(1,End::CheckDestroy);
                        for (usize slot=0;exact && slot<cls->fields.size();++slot)
                            exact=same_point(slot+2,End::DestroyMember,cls->fields.size()-slot-1);
                        if (exact) exact=same_point(cls->fields.size()+2,End::Discard);
                        if (exact) if (auto overlay=infer_independent_record_overlay(state,address,type,span)) {
                            address.address={AddressKind::Region,*overlay,{0,0}};
                            assign(frame,event.address,state.remember(address));
                        }
                    }
                    // A scalar placement in a raw allocation has its own live
                    // object obligation. Bind the consuming SSA operand to a
                    // separate lifetime identity before reading the value;
                    // retain uninitialized state if no store was proved.
                    if (event.kind==End::IndirectRelinquish && scalar(type) &&
                        address.address.kind==AddressKind::Region && !address.address.sum_member &&
                        !address.address.offset_symbol && address.address.offset.exact()) {
                        const auto backing=address.address.region;
                        auto& root=state.regions.at(backing);
                        const auto offset=address.address.offset.low;
                        if (!root.backing && !root.read_only && root.alive==Liveness::Live &&
                            root.nullness==Nullness::NonNull && !root.discarded_range &&
                            !root.foreign_consumed && root.objects.contains(offset) &&
                            same_object_type(root.objects.at(offset),type) && !root.object_regions.contains(offset)) {
                            thread_access(state,backing,true,span,true);
                            const auto width=size(type);
                            if (!width || !covered(state,root,address.address,*width))
                                fail(span,"relocation must establish the live complete object within its backing");
                            const auto child=state.fresh();
                            Region object;object.kind=RegionKind::Stack;object.alive=Liveness::Live;
                            object.nullness=Nullness::NonNull;object.owner_frame=root.owner_frame;
                            object.backing=backing;object.backing_offset=offset;object.placement_object=true;
                            object.object_type=type;object.extent=Interval::constant(*width);
                            object.alignment=native_alignment(type);
                            if (auto cell=root.cells.find(offset);cell!=root.cells.end() && same_object_type(cell->second.type,type))
                                object.cells.emplace(0,cell->second);
                            root.cells.erase(offset);root.symbolic_cells.clear();root.initialized_ranges.clear();
                            root.object_regions.emplace(offset,child);
                            state.regions.emplace(child,std::move(object));
                            address.address={AddressKind::Region,child,{0,0}};
                            assign(frame,event.address,state.remember(address));
                        }
                    }
                }
                if (address.address.kind != AddressKind::Region || address.address.offset_symbol ||
                    !address.address.offset.exact() || address.address.offset.low!=0)
                    fail(span,"lifetime endpoint lacks complete-object storage provenance");
                auto& region = state.regions.at(address.address.region);
                const auto id=address.address.region;
                if (state.inferred_array_subobject(id))
                    fail(span,"changing the lifetime of an inferred typed input element requires verified backing storage");
                thread_access(state,id,true,span,true);
                if (event.kind==End::SumPayloadEnd) {
                    if (!region.parent || region.alive!=Liveness::Live || region.owner_frame!=frame.id ||
                        region.declared_bytes || region.has_objects() || !state.pending_relinquish.contains(id) ||
                        state.pending_relinquish.at(id)!=frame.id)
                        fail(span,"tagged-union payload relocation has no matching live responsibility");
                    auto& parent=state.regions.at(region.parent);
                    const auto* sum_type=program.find(parent.object_type.class_type);
                    if (parent.alive!=Liveness::Live || !parent.cells.contains(0) || !sum_type || !sum_type->result_type ||
                        sum_type->failure_transport || std::none_of(parent.fields.begin(),parent.fields.end(),[&](const auto& slot){return slot.second==id;}))
                        fail(span,"relocated payload no longer belongs to its active tagged union");
                    const auto* payload_type=program.find(region.object_type.class_type);
                    const bool nested=payload_type && !scalar(region.object_type) &&
                        std::any_of(payload_type->fields.begin(),payload_type->fields.end(),[&](const auto& field){return !scalar(field.type);});
                    if (nested) {
                        if (!event.relocation_destination) fail(span,"nested tagged-union relocation lost its actual generated destination");
                        const auto destination=lookup(frame,event.relocation_destination);
                        check_scalar_lifetime(state,destination,span);
                        check_generated_sum_payload_destination(state,id,destination,frame.id,span);
                    }
                    state.pending_relinquish.erase(id);
                    region.explicit_end_origin=span;end_stack(state,id,span);
                    ++parent.sum_generation;parent.cells.clear();
                    state.effects.push_back("relocate active tagged-union payload and end its old lifetime");
                    continue;
                }
                if (event.kind==End::CheckDestroy) {
                    if (region.alive!=Liveness::Live || region.discarded_range)
                        fail(span,region.parent?"ordinary destruction would destroy an unoccupied member; reconstruct or abandon the enclosing object":"destruction requires a live occupied object");
                    continue;
                }
                if (event.kind==End::DestroyMember) {
                    if (region.alive!=Liveness::Live || region.discarded_range) fail(span,"member destruction requires a live enclosing object");
                    const auto type=region.object_type;
                    const auto* cls=program.find(type.class_type);
                    if (!cls) fail(span,"member destruction has no checked layout");
                    if (cls->result_type) {
                        if (cls->failure_transport || address.address.sum_member || !region.cells.contains(0))
                            fail(span,"tagged-union payload destruction requires an initialized ordinary sum");
                        const auto& sum=region.cells.at(0).value;
                        if (!sum.alternative || *sum.alternative+1!=event.member_index ||
                            *sum.alternative>=cls->result_alternatives.size())
                            fail(span,"destruction requires the active tagged-union alternative");
                        const auto payload_type=cls->result_alternatives[*sum.alternative];
                        if (auto at=region.fields.find(event.member_index); at!=region.fields.end()) {
                            auto& child=state.regions.at(at->second);
                            if (child.alive!=Liveness::Live || child.parent!=id || !same_object_type(child.object_type,payload_type) ||
                                child.declared_bytes || child.has_objects() || state.pending_relinquish.contains(at->second))
                                fail(span,"active tagged-union payload destruction has no matching live responsibility");
                            child.explicit_end_origin=span;end_stack(state,at->second,span);
                        } else if (!scalar(payload_type) || !sum.payload || !same_object_type(sum.payload->type,payload_type))
                            fail(span,"active payload destruction requires its initialized value or materialized subobject");
                        ++region.sum_generation;
                        region.cells.clear();
                        // Old aliases retain their generation or ended
                        // subobject identity, so neither can be revived.
                        state.effects.push_back("destroy active tagged-union payload");
                        continue;
                    }
                    Value member;
                    if (cls->array_element.class_type) {
                        // Trivial scalar arrays have no individually materialized
                        // element identities or observable element destructors.
                        if (scalar(cls->array_element)) continue;
                        member=array_element_address(state,address,type,event.member_index,span);
                    } else member=field_address(state,address,type,event.member_index,span);
                    auto& child=state.regions.at(member.address.region);
                    if (child.alive!=Liveness::Live || child.discarded_range)
                        fail(span,"ordinary destruction would destroy an unoccupied member; reconstruct or abandon the enclosing object");
                    if (child.declared_bytes || child.has_objects())
                        undestroyed(span,state,member.address.region,"member destruction leaves independently constructed objects alive");
                    if (!cls->array_element.class_type && event.member_index<cls->fields.size()) {
                        const auto field_type=cls->fields[event.member_index].type;
                        if (field_type.reference_access) {
                            const auto binding=load(state,member,field_type,span);
                            if (binding.type!=field_type || binding.address.kind!=AddressKind::Region || !state.regions.contains(binding.address.region))
                                fail(span,"reference member destruction requires its initialized binding slot");
                        }
                    }
                    const auto remember_end=[&](auto&& self,Id ended)->void {
                        auto& target=state.regions.at(ended);target.explicit_end_origin=span;
                        for (const auto& [slot,nested]:target.fields) self(self,nested);
                    };
                    remember_end(remember_end,member.address.region);
                    end_stack(state,member.address.region,span);
                    continue;
                }
                if (event.kind==End::TransferTemporary) {
                    // The preceding actual assignment store consumes the
                    // constructor's complete fresh value. Check the original
                    // allocation and exact source load, not a numerically
                    // equal pointer or an arbitrary local responsibility.
                    if (!event.relocation_destination || region.kind!=RegionKind::Stack || region.parent || region.backing ||
                        region.owner_frame!=frame.id || region.storage_frame!=frame.id || region.alive!=Liveness::Live ||
                        region.nullness!=Nullness::NonNull || region.failure_storage || region.lexical_replacement_storage ||
                        region.placement_object || region.storage_ended || region.discarded_range || region.foreign_consumed ||
                        region.native_exposed || region.native_global_publication_blocked || region.read_only || region.declared_bytes ||
                        region.has_objects() || region.occupant || !region.possible_releases.empty() || state.pending_relinquish.contains(id) ||
                        !generated_sum_payload_record(region.object_type) || !index)
                        fail(span,"assignment transfer requires its exact fresh unescaped complete temporary");
                    const auto& store=block.instructions.at(index-1);
                    if (store.kind!=I::Kind::Store || store.type!=region.object_type || store.arguments.size()!=2 ||
                        store.arguments[0]!=event.relocation_destination)
                        fail(span,"assignment temporary must end after its actual destination store");
                    usize allocations=0,loads=0;
                    for (const auto& candidate:fn.blocks) for (const auto& ins:candidate.instructions) {
                        if (ins.kind==I::Kind::Allocate && ins.result==event.address && !ins.boolean && ins.operand_type==region.object_type)
                            ++allocations;
                        if (ins.kind==I::Kind::Load && ins.result==store.arguments[1] && ins.type==region.object_type &&
                            ins.arguments.size()==1 && ins.arguments[0]==event.address) ++loads;
                    }
                    if (allocations!=1 || loads!=1)
                        fail(span,"assignment temporary needs its unique construction allocation and actual transferred value load");
                    const auto destination=lookup(frame,event.relocation_destination);
                    check_scalar_lifetime(state,destination,span);
                    check_generated_sum_payload_destination(state,id,destination,frame.id,span,true);
                    region.storage_ended=true;region.explicit_end_origin=span;end_stack(state,id,span);
                    state.effects.push_back("consume actual assigned temporary and retire its original storage generation");
                    continue;
                }
                if (event.kind==End::ReplaceLocal) {
                    // Only a compiler-owned lexical Allocate SSA can be
                    // rebound. The assignment's separately captured old
                    // designation must still name this exact live lifetime.
                    // No pointer/reference value or caller-owned root may
                    // renew itself by reaching the same numerical address.
                    if (!event.relocation_destination || event.relocation_destination==event.address || region.parent || region.placement_object ||
                        region.kind!=RegionKind::Stack || region.owner_frame!=frame.id || region.storage_frame!=frame.id ||
                        region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.read_only || region.failure_storage ||
                        region.storage_ended || region.discarded_range || region.foreign_consumed || region.native_exposed || region.native_global_publication_blocked ||
                        region.declared_bytes || region.has_objects() || state.pending_relinquish.contains(id) || !region.possible_releases.empty() ||
                        !generated_sum_payload_record(region.object_type))
                        fail(span,"built-in local replacement requires its actual live writable lexical owning slot");
                    usize owners=0,snapshots=0;
                    for (const auto& candidate:fn.blocks) for (const auto& instruction:candidate.instructions) {
                        if (instruction.result==event.address && instruction.kind==I::Kind::Allocate && !instruction.boolean &&
                            instruction.operand_type==region.object_type) ++owners;
                        if (instruction.result==event.relocation_destination && instruction.kind==I::Kind::Conversion &&
                            instruction.arguments.size()==1 && instruction.arguments[0]==event.address && instruction.type==instruction.operand_type)
                            ++snapshots;
                    }
                    const auto captured=lookup(frame,event.relocation_destination);
                    if (owners!=1 || snapshots!=1 || captured.type!=address.type || captured.address.kind!=AddressKind::Region ||
                        captured.address.region!=id || captured.address.sum_member || captured.address.offset_symbol ||
                        !captured.address.offset.exact() || captured.address.offset.low!=0)
                        fail(span,"local replacement requires its unique compiler-owned allocation and actual prior assignment designation");
                    const auto* cls=program.find(region.object_type.class_type);
                    const auto width=size(region.object_type),alignment=native_alignment(region.object_type);
                    if (!cls || !width || !alignment || !region.extent.exact() || region.extent.low!=*width ||
                        !region.alignment || region.alignment!=alignment || region.fields.size()!=cls->fields.size())
                        fail(span,"local replacement requires its complete checked layout and actual destroyed fields");
                    for (usize slot=0;slot<cls->fields.size();++slot) {
                        const auto found=region.fields.find(slot);
                        if (found==region.fields.end()) fail(span,"local replacement lacks an actual destroyed field");
                        const auto& child=state.regions.at(found->second);
                        if (child.parent!=id || child.alive!=Liveness::Dead || !same_object_type(child.object_type,cls->fields[slot].type) ||
                            child.declared_bytes || child.has_objects() || state.pending_relinquish.contains(found->second))
                            fail(span,"local replacement cannot revive an undestroyed field or retain an old object debt");
                    }
                    const auto backing=region.lexical_replacement_storage?region.backing:id;
                    if (!backing || !state.regions.contains(backing) || (!region.lexical_replacement_storage && (region.backing || region.occupant)) ||
                        (region.lexical_replacement_storage && (id==backing || region.backing_offset!=0)))
                        fail(span,"local replacement requires its exact original lexical physical slot");
                    auto& physical=state.regions.at(backing);
                    if (physical.kind!=RegionKind::Stack || physical.storage_frame!=frame.id || physical.owner_frame!=frame.id ||
                        physical.parent || physical.backing || physical.placement_object || physical.lexical_replacement_storage || physical.failure_storage ||
                        physical.storage_ended || physical.read_only || physical.native_exposed || physical.native_global_publication_blocked ||
                        physical.foreign_consumed || physical.discarded_range || physical.declared_bytes || physical.has_objects() ||
                        physical.nullness!=Nullness::NonNull || physical.object_type!=region.object_type || !physical.extent.exact() || physical.extent.low!=*width ||
                        physical.alignment!=alignment || !physical.possible_releases.empty() || state.pending_relinquish.contains(backing) ||
                        (region.lexical_replacement_storage && (physical.alive!=Liveness::Dead || physical.occupant!=id)))
                        fail(span,"local replacement requires its original exact unescaped lexical storage");
                    const auto type=region.object_type;
                    region.explicit_end_origin=span;end_stack(state,id,span);
                    const auto fresh=state.fresh();Region object;
                    object.kind=RegionKind::Stack;object.alive=Liveness::Live;object.nullness=Nullness::NonNull;
                    object.owner_frame=frame.id;object.storage_frame=frame.id;object.backing=backing;
                    object.lexical_replacement_storage=true;object.object_type=type;object.extent=Interval::constant(*width);object.alignment=alignment;
                    state.regions.emplace(fresh,std::move(object));physical.occupant=fresh;
                    address.address={AddressKind::Region,fresh,{0,0}};
                    auto current=state.remember(address);
                    assign(frame,event.address,current);assign(frame,event.relocation_destination,current);
                    state.effects.push_back("replace owning lexical local with fresh object generation in its original storage");
                    continue;
                }
                if (event.kind==End::ReplaceMember) {
                    // The compiler emitted this exact endpoint only after
                    // executing the old member's complete destructor and
                    // reverse member-destruction events. Its immediately
                    // paired placement transition must target the same
                    // assignment-only SSA designation and exact type.
                    const auto* next=lifetime_transitions.match(transition_cursor,block_id,index);
                    if (!next || !next->begin || next->count || next->address!=event.address ||
                        !same_object_type(next->type,region.object_type) || !region.parent ||
                        region.alive!=Liveness::Live || region.nullness!=Nullness::NonNull || region.read_only ||
                        region.discarded_range || region.storage_ended || region.foreign_consumed || region.native_exposed || region.native_global_publication_blocked ||
                        region.declared_bytes || region.has_objects() || state.pending_relinquish.contains(id) ||
                        (region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global) || !generated_sum_payload_record(region.object_type))
                        fail(span,"built-in member replacement requires a destroyed ordinary record in its exact current writable slot");
                    const auto* definition=program.find(region.object_type.class_type);
                    const auto width=size(region.object_type),alignment=native_alignment(region.object_type);
                    if (!definition || !width || !alignment || !region.extent.exact() || region.extent.low!=*width ||
                        !region.alignment || region.alignment!=alignment || region.fields.size()!=definition->fields.size())
                        fail(span,"member replacement requires its complete checked layout and actual ended fields");
                    for (usize slot=0;slot<definition->fields.size();++slot) {
                        const auto found=region.fields.find(slot);
                        if (found==region.fields.end()) fail(span,"member replacement lacks an actual destroyed field");
                        const auto& child=state.regions.at(found->second);
                        if (child.parent!=id || child.alive!=Liveness::Dead || !same_object_type(child.object_type,definition->fields[slot].type) ||
                            child.declared_bytes || child.has_objects() || state.pending_relinquish.contains(found->second))
                            fail(span,"member replacement cannot revive an undestroyed field or retain an old object debt");
                    }
                    const auto& enclosing=state.regions.at(region.parent);
                    const auto* parent_type=program.find(enclosing.object_type.class_type);
                    std::optional<usize> slot;
                    for (const auto& [index,member]:enclosing.fields) if (member==id) {
                        if (slot) fail(span,"member replacement requires one unique enclosing storage slot");
                        slot=index;
                    }
                    if (!slot || !parent_type || !record(enclosing.object_type) || *slot>=parent_type->fields.size() ||
                        parent_type->fields[*slot].base || !same_object_type(parent_type->fields[*slot].type,region.object_type))
                        fail(span,"member replacement requires its actual ordinary member slot in the enclosing record");
                    // The enclosing graph itself remains live. In particular
                    // a dead enclosing object or a reused heap/stack backing
                    // cannot become replacement authority through a field.
                    std::set<Id> visited;
                    for (auto ancestor=region.parent;ancestor;) {
                        if (!visited.insert(ancestor).second || visited.size()>64) fail(span,"member replacement requires a bounded noncyclic enclosing graph");
                        const auto& owner=state.regions.at(ancestor);
                        if (owner.alive!=Liveness::Live || owner.nullness!=Nullness::NonNull || owner.read_only ||
                            owner.discarded_range || owner.storage_ended || owner.foreign_consumed || owner.native_exposed ||
                            owner.native_global_publication_blocked || owner.native_opaque || owner.kind==RegionKind::Parameter ||
                            owner.kind==RegionKind::External || state.pending_relinquish.contains(ancestor))
                            fail(span,"member replacement requires its live writable enclosing lifetime");
                        if (owner.parent) {
                            const auto& upper=state.regions.at(owner.parent);
                            const auto* upper_type=program.find(upper.object_type.class_type);
                            std::optional<usize> current_slot;
                            for (const auto& [index,member]:upper.fields) if (member==ancestor) {
                                if (current_slot) fail(span,"member replacement requires one unique enclosing slot");
                                current_slot=index;
                            }
                            if (!current_slot || !upper_type || !record(upper.object_type) || upper_type->result_type || upper_type->untagged_union ||
                                *current_slot>=upper_type->fields.size() || upper_type->fields[*current_slot].type!=owner.object_type)
                                fail(span,"member replacement lost an exact typed enclosing member identity");
                        } else if (owner.backing) {
                            const auto& physical=state.regions.at(owner.backing);
                            if (physical.storage_ended || physical.read_only || physical.foreign_consumed || physical.discarded_range ||
                                physical.native_exposed || physical.native_global_publication_blocked || physical.native_opaque ||
                                state.pending_relinquish.contains(owner.backing))
                                fail(span,"member replacement requires its actual writable physical backing");
                            const auto owner_width=size(owner.object_type),owner_alignment=native_alignment(owner.object_type);
                            if (!owner_width || !owner_alignment || *owner_alignment<=0)
                                fail(span,"member replacement requires the complete enclosing native layout");
                            if (physical.kind==RegionKind::Resource || physical.declared_bytes || physical.object_regions.contains(owner.backing_offset)) {
                                const auto object=physical.object_regions.find(owner.backing_offset);
                                const auto layout=physical.objects.find(owner.backing_offset);
                                const auto finish=add(owner.backing_offset,*owner_width);
                                const auto alignment=proved_alignment(state,physical);
                                if (physical.alive!=Liveness::Live || physical.nullness!=Nullness::NonNull || object==physical.object_regions.end() ||
                                    object->second!=ancestor || layout==physical.objects.end() || layout->second!=owner.object_type ||
                                    owner.backing_offset<0 || !finish || !proven_extent_at_least(state,physical,*finish) || !alignment ||
                                    *alignment<*owner_alignment || owner.backing_offset%*owner_alignment!=0)
                                    fail(span,"member replacement requires the actual live in-bounds aligned typed allocation object");
                            } else if (physical.occupant!=ancestor || physical.object_type!=owner.object_type || physical.alive!=Liveness::Dead ||
                                physical.nullness!=Nullness::NonNull || owner.backing_offset!=0 || !physical.extent.exact() ||
                                physical.extent.low!=*owner_width || !physical.alignment || *physical.alignment<*owner_alignment)
                                fail(span,"member replacement requires its exact retained complete-object storage");
                        }
                        ancestor=owner.parent;
                    }
                    // The placement handler creates a fresh member region
                    // and updates the enclosing slot. Every old alias still
                    // names this dead region or one of its ended children.
                    region.explicit_end_origin=span;end_stack(state,id,span);
                    state.effects.push_back("end old member lifetime for built-in replacement");
                    continue;
                }
                if (event.kind==End::MemberRelinquish || event.kind==End::MemberEnd) {
                    if (event.kind==End::MemberEnd && region.parent && region.alive==Liveness::Dead && region.invalidating_call.file &&
                        !state.pending_relinquish.contains(id)) {
                        // A custom consuming move constructor completed the
                        // extraction at its call boundary; do not end it twice.
                        const auto& enclosing=state.regions.at(region.parent);
                        if (enclosing.alive==Liveness::Live && std::any_of(enclosing.fields.begin(),enclosing.fields.end(),[&](const auto& slot){return slot.second==id;})) continue;
                    }
                    if (!region.parent || region.alive!=Liveness::Live || region.read_only || region.discarded_range ||
                        (region.kind!=RegionKind::Stack && region.kind!=RegionKind::Global))
                        fail(span,"member extraction requires a live writable subobject");
                    const auto& parent=state.regions.at(region.parent);
                    if (parent.alive!=Liveness::Live || std::none_of(parent.fields.begin(),parent.fields.end(),[&](const auto& slot){return slot.second==id;}))
                        fail(span,"member extraction requires its live enclosing object and current member identity");
                    if (event.kind==End::MemberRelinquish) {
                        if (!state.pending_relinquish.emplace(id,frame.id).second)
                            fail(span,"member responsibility has already been relinquished");
                    } else {
                        auto pending=state.pending_relinquish.find(id);
                        if (pending==state.pending_relinquish.end() || pending->second!=frame.id)
                            fail(span,"member lifetime end has no matching extraction");
                        if (region.declared_bytes || region.has_objects())
                            undestroyed(span,state,id,"member extraction leaves independently constructed objects alive");
                        state.pending_relinquish.erase(pending);
                        const auto remember_end=[&](auto&& self,Id ended)->void {
                            auto& target=state.regions.at(ended);target.explicit_end_origin=span;
                            for (const auto& [slot,child]:target.fields) self(self,child);
                        };
                        remember_end(remember_end,id);
                        end_stack(state,id,span);
                    }
                    continue;
                }
                if (event.kind==End::Scope || event.kind==End::ConditionalScope) {
                    if (region.kind != RegionKind::Stack || region.owner_frame != frame.id)
                        fail(span,"scope cleanup is not a local storage endpoint");
                    if (region.declared_bytes || region.has_objects() || (region.placement_object && region.alive==Liveness::Live) ||
                        (region.occupant && state.regions.at(region.occupant).alive==Liveness::Live))
                        undestroyed(span,state,id,"storage scope ends with a placement-constructed object still alive");
                    if (region.lexical_replacement_storage) {
                        const auto found=state.regions.find(region.backing);
                        if (found==state.regions.end() || found->second.occupant!=id || found->second.storage_frame!=frame.id ||
                            found->second.storage_ended || found->second.alive!=Liveness::Dead || found->second.object_type!=region.object_type)
                            fail(span,"lexical replacement scope lost its original physical storage obligation");
                        found->second.storage_ended=true;
                    }
                    if (region.storage_frame==frame.id) region.storage_ended=true;
                    if (event.kind==End::ConditionalScope) region.explicit_end_origin=span;
                    end_stack(state,id,span);
                } else {
                    if (region.alive==Liveness::Dead || region.discarded_range)
                        fail(span,"cannot relinquish or end an invalidated object lifetime");
                    // Owning stack locals already have a destruction bearer.
                    // Ordinary pointers do not acquire that existing debt.
                    if (event.kind==End::IndirectRelinquish) {
                        if (region.placement_object && !region.parent) {
                            if (!state.pending_relinquish.emplace(id,frame.id).second)
                                fail(span,"object destruction responsibility has already been relinquished");
                            // The actual consuming call must receive the
                            // resolved live object identity, not its raw
                            // backing designation. Only this SSA operand is
                            // rebound; previously acquired aliases remain.
                            assign(frame,event.address,state.remember(address));
                            continue;
                        }
                        if (region.kind==RegionKind::Stack)
                            fail(span,"indirect relinquishment requires an object without a destruction responsibility bearer");
                        // The source-only consumer can establish an incoming
                        // independent placement and then replay this exact
                        // destruction. Do not classify owned locals, null,
                        // ended members, aliases created inside the body or
                        // concrete caller failures as missing capabilities.
                        auto designated=address.type;
                        if (designated.pointer_depth) designated.remove_pointers();
                        designated.reference_access=0;
                        if (state.infer_requirements && state.infer_independent_object_end &&
                            !state.running_program && !state.independent_library_globals &&
                            !independent_object_inference_probe_depth && !state.has_children() && !state.child_first_id &&
                            region.kind==RegionKind::Parameter && region.parameter && !region.parent && !region.backing &&
                            !region.native_exposed && !region.read_only && !region.discarded_range &&
                            !region.foreign_consumed && !region.storage_ended && !region.declared_bytes &&
                            !region.has_objects() && region.object_regions.empty() && region.ended_objects.empty() &&
                            !region.borrowed_value && !region.native_module_lease && state.pending_relinquish.empty() &&
                            std::all_of(region.possible_releases.begin(),region.possible_releases.end(),[&](Id killed) {
                                return state.disjoint.contains(pair(id,killed));
                            }) &&
                            region.alive!=Liveness::Dead && region.nullness!=Nullness::Null &&
                            address.type.pointer_depth==1 &&
                            (address.type.reference_access==2 || (!address.type.reference_access && address.type.mutable_pointee())) &&
                            record(region.object_type) && same_object_type(region.object_type,designated)) {
                            try { fail(span,"indirect lifetime end requires a supported independent object lifetime from the caller"); }
                            catch (Failure& failure) {
                                failure.caller_object_capability=Failure::CallerObjectCapability{
                                    *region.parameter,region.parameter_path,region.object_type,span};
                                throw;
                            }
                        }
                        fail(span,"indirect lifetime end requires a supported independent object lifetime");
                    }
                    const auto* complete=program.find(region.object_type.class_type);
                    const bool array=complete && complete->array_element.class_type &&
                        (structured_array(region.object_type) || size(region.object_type).has_value());
                    const bool tagged_sum=complete && complete->result_type && !complete->failure_transport &&
                        !region.object_type.pointer_depth;
                    const auto transfer=state.pending_relinquish.find(id);
                    const bool independent_end=region.placement_object && transfer!=state.pending_relinquish.end() && transfer->second==frame.id &&
                        (event.kind==End::Discard || event.kind==End::Abandon);
                    if (region.kind!=RegionKind::Stack || (region.owner_frame!=frame.id && !independent_end) || region.parent ||
                        (!scalar(region.object_type) && !record(region.object_type) && !array && !tagged_sum))
                        fail(span,"explicit lifetime end requires a supported complete local object");
                    if (event.kind==End::DirectRelinquish) {
                        if (!state.pending_relinquish.emplace(id,frame.id).second)
                            fail(span,"object destruction responsibility has already been relinquished");
                        continue;
                    }
                    state.pending_relinquish.erase(id);
                    if (region.declared_bytes || region.has_objects())
                        undestroyed(span,state,id,"explicit lifetime end does not destroy independently constructed objects");
                    if (event.kind==End::Abandon) {
                        const auto note=[&](auto&& self,const Region& owner)->void {
                            for (const auto& [offset,cell]:owner.cells) {
                                const auto& value=cell.value;
                                if (value.address.kind!=AddressKind::Region) continue;
                                auto& target=state.regions.at(value.address.region);
                                if (target.declared_bytes || target.has_objects()) target.abandonment_origin=span;
                            }
                            for (const auto& [field,child]:owner.fields) self(self,state.regions.at(child));
                        };
                        note(note,region);
                    }
                    const auto remember_end=[&](auto&& self,Id ended)->void {
                        auto& target=state.regions.at(ended);
                        target.explicit_end_origin=span;
                        for (const auto& [field,child]:target.fields) self(self,child);
                    };
                    remember_end(remember_end,id);
                    if (region.placement_object && region.backing) {
                        auto& backing=state.regions.at(region.backing);
                        if (backing.class_tail) {
                            const auto stride=size(backing.class_tail->type);
                            const auto first=stride?multiply_nonnegative(backing.class_tail->first,*stride):std::optional<i64>{};
                            if (!first || region.backing_offset>=*first)
                                fail(span,"individual destruction inside a summarized class range needs a checked range shortening");
                        }
                        auto overlay=backing.object_regions.find(region.backing_offset);
                        if (overlay!=backing.object_regions.end() && overlay->second==id) {
                            // Scalar backing designations do not carry a
                            // generation. Keep the retired slot tombstone so
                            // neither raw stale aliases nor reconstruction
                            // can silently revive that identity.
                            if (scalar(region.object_type)) {
                                backing.ended_objects.insert_or_assign(region.backing_offset,region.object_type);
                                backing.scalar_lifetimes.erase(region.backing_offset);
                                backing.cells.erase(region.backing_offset);
                                backing.initialized_all=false;backing.initialized_ranges.clear();
                            }
                            backing.object_regions.erase(overlay);backing.objects.erase(region.backing_offset);
                            if (auto inferred=state.inferred_independent_object_ends.find(id);
                                inferred!=state.inferred_independent_object_ends.end()) {
                                if (event.kind!=End::Discard || inferred->second.completed ||
                                    inferred->second.raw_backing!=region.backing)
                                    fail(span,"inferred complete-object end lost its exact source endpoint");
                                inferred->second.completed=true;
                                // A typed alias to the incoming argument must
                                // not re-infer its old object after destruction.
                                // Raw storage remains available to the exact
                                // release operation; no new placement/read
                                // capability is inferred for this retired range.
                                backing.discarded_range=true;backing.explicit_end_origin=span;
                                backing.ended_objects.insert_or_assign(0,inferred->second.type);
                                const auto raw_id=region.backing;
                                for (auto& [other_id,other]:state.regions)
                                    if (other_id!=raw_id && other.kind==RegionKind::Parameter &&
                                        !state.disjoint.contains(pair(raw_id,other_id))) {
                                        other.possible_releases.insert(raw_id);
                                        if (!other.parent) other.cells.clear();
                                    }
                                state.effects.push_back("end independently placed incoming complete object "+describe_region(state,raw_id));
                            }
                        }
                    }
                    end_stack(state,id,span);
                }
            }
            for (;const auto* transition=lifetime_transitions.match(transition_cursor,block_id,index);++transition_cursor)
                lifetime_transition(state,frame,*transition);
            if (fn.id==test_entry) for (const auto& event:harness_boundaries)
                if (event.block==block_id && event.before_instruction==index) {
                    if (event.begin) {
                        auto bookkeeping=lookup(frame,event.bookkeeping);
                        if (bookkeeping.address.kind!=AddressKind::Region || frame.harness_snapshots.contains(event.group))
                            fail(event.span,"invalid proof-only nested harness boundary");
                        frame.harness_snapshots.emplace(event.group,
                            std::make_shared<const PreservationSnapshot>(capture_preservation(state,bookkeeping.address.region)));
                    } else {
                        const auto found=frame.harness_snapshots.find(event.group);
                        if (found==frame.harness_snapshots.end()) fail(event.span,"nested harness proof boundary has no incoming state");
                        check_preservation(state,*found->second,event.span);
                        frame.harness_snapshots.erase(found);
                    }
                }
            if (index == block.instructions.size()) break;
            const auto& ins = block.instructions[index];
            if (receiver_trace) {
                if (ins.kind==I::Kind::IndirectCall)
                    fail(ins.span,"receiver induction cannot execute an indirect effect");
                if (ins.kind==I::Kind::Call) {
                    const auto* callee=program.find(ins.callee);
                    if (!callee || callee->external || callee->native_extern || callee->abstract_contract ||
                        !callee->function_abi.empty() || callee->inline_imported || callee->program_lifetime_helper ||
                        primitives.contains(callee->id.index()))
                        fail(ins.span,"receiver induction cannot execute opaque or native effects");
                }
            }
            point(fn,state,frame,ins);
            if (ins.kind == I::Kind::Call || ins.kind == I::Kind::IndirectCall) {
                Function::ID target = ins.callee;
                usize first = 0;
                if (ins.kind == I::Kind::IndirectCall) {
                    const auto pointer = lookup(frame,ins.arguments.at(0));
                    target = pointer.function; first = 1;
                    if (!target) fail(ins.span,"indirect call has no proven state-transition contract");
                    const auto* signature = program.find(ins.operand_type.class_type);
                    const auto* definition = program.find(target);
                    if (!signature || !signature->function_signature || !definition ||
                        signature->signature_types.size() != definition->parameters.size()+1 ||
                        signature->signature_types.front() != definition->return_type ||
                        signature->function_abi != definition->function_abi)
                        fail(ins.span,"indirect call ABI contract does not match its known target");
                    for (usize i=0;i<definition->parameters.size();++i)
                        if (signature->signature_types[i+1] != definition->parameters[i].type)
                            fail(ins.span,"indirect call parameter contract mismatch");
                }
                const auto* callee = program.find(target);
                if (!callee) fail(ins.span,"call has no state transition graph");
                std::vector<Value> args;
                for (usize i=first;i<ins.arguments.size();++i) args.push_back(lookup(frame,ins.arguments[i]));
                const auto proof_operation=callee->function_abi==core::intrinsic_binding
                    ? core::find_intrinsic(identifiers.find(callee->name)) : core::Intrinsic::None;
                if (proof_operation==core::Intrinsic::AbstractObserveNonalertableSleep) {
                    if (!fn.abstract_contract || !fn.external || fn.function_abi!="\"system\"" || !ins.boolean ||
                        !args.empty() || !frame.abstract_observation || frame.abstract_observation->type.pointer_depth ||
                        frame.abstract_observation->type.reference_access || builtin(frame.abstract_observation->type)!=K::kw_void ||
                        fn.parameters.size()!=1 || fn.parameters[0].type.pointer_depth || fn.parameters[0].type.reference_access ||
                        builtin(fn.parameters[0].type)!=K::kw_u32)
                        fail(ins.span,"nonalertable sleep claim requires the actual observed native void operation with one u32 duration");
                    // The provider claims the scheduling operation itself
                    // performs no callback dispatch or mutation of
                    // Cinnabar-observable memory, identities or resources.
                    // It grants no backing, access,
                    // synchronization, lifetime, or termination guarantees.
                    state.effects.push_back("observe nonalertable native sleep without Cinnabar state mutation");
                    point(fn,state,frame,ins,true);
                    continue;
                }
                if (proof_operation==core::Intrinsic::AbstractCurrentThreadId) {
                    if (!fn.abstract_contract || !ins.boolean || !frame.abstract_observation || args.size()!=1 ||
                        args[0].type!=frame.abstract_observation->type || args[0].symbol!=frame.abstract_observation->symbol ||
                        builtin(args[0].type)!=K::kw_u32 || !args[0].symbol)
                        fail(ins.span,"current-thread identity requires the actual observed native u32 result");
                    state.native_thread_observations.insert_or_assign(args[0].symbol,state.current_thread_identity);
                    state.effects.push_back("observe current logical thread's stable native identifier");
                    point(fn,state,frame,ins,true);
                    continue;
                }
                if (core::abstract_address_intrinsic(proof_operation)) {
                    if (!fn.abstract_contract || !ins.boolean)
                        fail(ins.span,"native address synchronization requires an abstract native contract");
                    abstract_address_sync(*callee,state,frame,args,ins.span);
                    if (retry_trace && proof_operation==core::Intrinsic::AbstractWaitAddress)
                        retry_trace->waits.push_back(args.front().address.region);
                    point(fn,state,frame,ins,true);
                    continue;
                }
                if (core::abstract_module_intrinsic(proof_operation)) {
                    // This initial loader boundary is lexical: the native
                    // declaration, not an ordinary or indirect helper, makes
                    // the explicit effect claim and observes its own result.
                    if (!fn.abstract_contract || !fn.external || !ins.boolean)
                        fail(ins.span,"module lease effects require a direct abstract native contract");
                    auto outcomes=abstract_module_call(*callee,std::move(state),frame,args,ins.span);
                    if (outcomes.empty()) goto next_path;
                    if (outcomes.size()==1 && !outcomes.front().terminated) {
                        state=std::move(outcomes.front().state());
                        assign(frame,ins.result,std::move(outcomes.front().result));
                        point(fn,state,frame,ins,true);
                        continue;
                    }
                    for (auto at=outcomes.rbegin();at!=outcomes.rend();++at) {
                        if (at->terminated) queue_outcome(std::move(*at));
                        else queue_resume(Resume{std::move(at->path),frame,block_id,index+1,&ins,std::move(at->result)});
                    }
                    goto next_path;
                }
                if (core::abstract_thread_intrinsic(proof_operation)) {
                    if (!fn.abstract_contract || !ins.boolean)
                        fail(ins.span,"thread proof operation requires an abstract native contract");
                    auto outcomes=abstract_thread_call(*callee,std::move(state),frame,args,ins.span);
                    if (outcomes.empty()) goto next_path;
                    if (outcomes.size()==1 && !outcomes.front().terminated) {
                        state=std::move(outcomes.front().state());
                        assign(frame,ins.result,std::move(outcomes.front().result));
                        point(fn,state,frame,ins,true);
                        continue;
                    }
                    for (auto at=outcomes.rbegin();at!=outcomes.rend();++at) {
                        if (at->terminated) queue_outcome(std::move(*at));
                        else queue_resume(Resume{std::move(at->path),frame,block_id,index+1,&ins,std::move(at->result)});
                    }
                    goto next_path;
                }
                if (core::abstract_window_class_intrinsic(proof_operation)) {
                    if (!fn.abstract_contract || !fn.external || !ins.boolean)
                        fail(ins.span,"window class effects require their direct abstract native contract");
                    auto outcomes=native_window_class_operation(std::move(state),frame,fn,proof_operation,args,ins.span);
                    if (outcomes.empty()) goto next_path;
                    if (outcomes.size()==1 && !outcomes.front().terminated) {
                        state=std::move(outcomes.front().state());
                        assign(frame,ins.result,std::move(outcomes.front().result));
                        point(fn,state,frame,ins,true);
                        continue;
                    }
                    for (auto at=outcomes.rbegin();at!=outcomes.rend();++at) {
                        if (at->terminated) queue_outcome(std::move(*at));
                        else queue_resume(Resume{std::move(at->path),frame,block_id,index+1,&ins,std::move(at->result)});
                    }
                    goto next_path;
                }
                if (core::abstract_proof_intrinsic(proof_operation)) {
                    if (!fn.abstract_contract || !ins.boolean || (args.empty() && proof_operation!=core::Intrinsic::AbstractRequireScopedSynchronousIo))
                        fail(ins.span,"abstract proof intrinsic requires an abstract contract");
                    if (proof_operation==core::Intrinsic::AbstractObserveTermination) {
                        if (!fn.external || !frame.abstract_observation || args.size()!=1 || builtin(frame.abstract_observation->type)!=K::kw_void)
                            fail(ins.span,"native termination requires its actual void observation");
                        const auto cleanup=state.interval(args[0]);
                        if (!cleanup.exact() || (cleanup.low!=0 && cleanup.low!=1)) fail(ins.span,"native termination cleanup must be known");
                        Primitive primitive;primitive.kind=Primitive::Kind::Terminate;primitive.program_cleanup=cleanup.low==1;
                        guard_native_stack(ins.span);
                        auto outcomes=apply_primitive(fn,primitive,std::move(state),frame.abstract_native_arguments,frame.id,ins.span);
                        for (auto& outcome:outcomes) complete_outcome(std::move(outcome));
                        goto next_path;
                    } else if (proof_operation==core::Intrinsic::AbstractRequireNonretainingFill) {
                        if (!exact_nonretaining_memset(fn) || frame.abstract_observation || frame.abstract_nonretaining_fill_checked || args.size()!=3 ||
                            frame.abstract_native_arguments.size()!=3)
                            fail(ins.span,"nonretaining fill requires its exact ordered native observation and closed effect provider");
                        for (usize index=0;index<args.size();++index) {
                            const auto& original=frame.abstract_native_arguments[index];
                            if (args[index].type!=original.type || !compare(state,K::punc_equalequal,args[index],original).value_or(false))
                                fail(ins.span,"nonretaining fill must designate exact original native arguments");
                        }
                        frame.abstract_nonretaining_fill_checked=true;
                    } else if (proof_operation==core::Intrinsic::AbstractObserveCopy || proof_operation==core::Intrinsic::AbstractObserveFill ||
                        proof_operation==core::Intrinsic::AbstractObserveCompare) {
                        const bool copy=proof_operation==core::Intrinsic::AbstractObserveCopy,fill=proof_operation==core::Intrinsic::AbstractObserveFill;
                        if (!frame.abstract_observation || args.size()!=(copy?5:4) || frame.abstract_native_arguments.size()!=3 ||
                            args.back().symbol!=frame.abstract_observation->symbol || args.back().type!=frame.abstract_observation->type)
                            fail(ins.span,"native representation effect requires the original arguments and actual observed result");
                        for (usize index=0;index<3;++index) {
                            const auto& original=frame.abstract_native_arguments[index];
                            if (original.type!=args[index].type || !compare(state,K::punc_equalequal,original,args[index]).value_or(false))
                                fail(ins.span,"native representation effect must designate the original arguments");
                        }
                        Primitive primitive;primitive.kind=copy?Primitive::Kind::Copy:fill?Primitive::Kind::Fill:Primitive::Kind::CompareBytes;
                        primitive.address_parameter=0;primitive.source_parameter=1;primitive.extent_parameter=2;
                        if (copy) {
                            const auto overlap=state.interval(args[3]);
                            if (!overlap.exact() || (overlap.low!=0 && overlap.low!=1)) fail(ins.span,"native copy overlap policy must be known");
                            primitive.may_overlap=overlap.low==1;
                        }
                        // Reuse the checked representation transition. Its
                        // mathematically derived result restricts, but never
                        // replaces, the actual observed native result identity.
                        Value predicted_result;
                        if (frame.abstract_nonretaining_fill_checked) {
                            if (!fill || frame.abstract_nonretaining_fill_observed || !frame.abstract_nonretaining_fill_result)
                                fail(ins.span,"nonretaining fill must observe its one already checked native write");
                            predicted_result=*frame.abstract_nonretaining_fill_result;
                            frame.abstract_nonretaining_fill_observed=true;
                        } else {
                            Function effect=*callee;effect.return_type=args.back().type;
                            const std::vector<Value> operands(args.begin(),args.begin()+3);
                            guard_native_stack(ins.span);
                            auto outcomes=apply_primitive(effect,primitive,std::move(state),operands,frame.id,ins.span);
                            if (outcomes.size()!=1 || outcomes.front().terminated) fail(ins.span,"native representation transition must have a single returning outcome");
                            auto outcome=std::move(outcomes.front());state=std::move(outcome.state());
                            predicted_result=std::move(outcome.result);
                        }
                        const auto observed=*frame.abstract_observation;
                        if (copy || fill) {
                            // The specification guarantees the result is the
                            // original destination address; retain its actual
                            // observation symbol, binding only its provenance.
                            auto alias=predicted_result;alias.symbol=observed.symbol;
                            state.symbols.insert_or_assign(observed.symbol,std::move(alias));
                        } else {
                            const auto predicted=state.interval(predicted_result);auto actual=state.interval(observed);
                            if (predicted.low_known && (!actual.low_known || predicted.low>actual.low)) {actual.low=predicted.low;actual.low_known=true;}
                            if (predicted.high_known && (!actual.high_known || predicted.high<actual.high)) {actual.high=predicted.high;actual.high_known=true;}
                            if (actual.bounded() && actual.low>actual.high) fail(ins.span,"native comparison contradicts its observed outcome");
                            state.set_interval(observed.symbol,actual);
                        }
                    } else if (proof_operation==core::Intrinsic::AbstractObserveScalarRange) {
                        if (!frame.abstract_observation || args.size()!=3 || args[0].symbol!=frame.abstract_observation->symbol ||
                            args[0].type!=frame.abstract_observation->type)
                            fail(ins.span,"native scalar guarantee requires the actual observed result");
                        const auto kind=builtin(args[0].type);const auto width=program.target_layout.pointer_size;
                        const auto lower=mathematical_range(state,args[1],kind,width),upper=mathematical_range(state,args[2],kind,width);
                        auto observed=mathematical_range(state,args[0],kind,width);
                        if (!lower.exact() || !upper.exact() || lower.low.sgt(upper.low))
                            fail(ins.span,"native scalar guarantee requires ordered exact bounds");
                        observed.low=math_max(observed.low,lower.low);observed.high=math_min(observed.high,upper.low);
                        if (observed.low.sgt(observed.high)) fail(ins.span,"native scalar guarantee contradicts its observed outcome");
                        set_math_range(state.symbols.at(args[0].symbol),observed);state.set_interval(args[0].symbol,project_math(observed));
                        state.effects.push_back("constrain the actual observed native scalar result");
                    } else if (proof_operation==core::Intrinsic::AbstractObserveBorrowedHandle ||
                        proof_operation==core::Intrinsic::AbstractObservePointerRepresentation || proof_operation==core::Intrinsic::AbstractRequireHandleUse) {
                        if (args.empty() || args.size()!=(proof_operation==core::Intrinsic::AbstractObserveBorrowedHandle?1:2))
                            fail(ins.span,"invalid opaque native handle observation arguments");
                        native_opaque_use(state,frame,args[0],args.size()==2?&args[1]:nullptr,proof_operation,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireOpaqueStorage ||
                        proof_operation==core::Intrinsic::AbstractObserveOpaqueStorage || proof_operation==core::Intrinsic::AbstractRequireOpaqueLifetime ||
                        proof_operation==core::Intrinsic::AbstractRequireOpaqueRetainedHandle || proof_operation==core::Intrinsic::AbstractRequireNativeRecord ||
                        proof_operation==core::Intrinsic::AbstractObserveOpaqueEnd || proof_operation==core::Intrinsic::AbstractRequireHandleArray ||
                        proof_operation==core::Intrinsic::AbstractObserveOpaqueHandleArray) {
                        native_opaque_object(state,frame,*callee,args,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireOwnedHandleOutput ||
                        proof_operation==core::Intrinsic::AbstractObserveOwnedHandleOutput) {
                        const bool observe=proof_operation==core::Intrinsic::AbstractObserveOwnedHandleOutput;
                        if (args.empty() || (args.size()!=(observe?2:1) && !(observe && args.size()==3)) || !args[0].symbol ||
                            std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original){
                                return original.type==args[0].type && original.symbol==args[0].symbol;
                            })) fail(ins.span,"owned native handle output must designate an original native argument");
                        if (observe) {
                            if (!frame.abstract_observation || !frame.abstract_owned_handle_outputs.contains(args[0].symbol))
                                fail(ins.span,"owned native handle output requires checked original storage and native observation");
                            const auto success=state.interval(args[1]);
                            if (!success.exact() || (success.low!=0 && success.low!=1)) fail(ins.span,"native handle output outcome must be established");
                            bool inheritable=false;
                            if (args.size()==3) {
                                const auto inherit=state.interval(args[2]);
                                if (!inherit.exact() || (inherit.low!=0 && inherit.low!=1)) fail(ins.span,"native handle inheritance capability must be established");
                                inheritable=inherit.low==1;
                            }
                            native_handle_output(state,frame,args[0],success.low==1,inheritable,ins.span);
                        } else {
                            if (frame.abstract_observation) fail(ins.span,"native handle output requirement must precede observation");
                            native_handle_output(state,frame,args[0],std::nullopt,false,ins.span);
                            frame.abstract_owned_handle_outputs.insert(args[0].symbol);
                        }
                    } else if (proof_operation==core::Intrinsic::AbstractObserveSynchronousHandle ||
                        proof_operation==core::Intrinsic::AbstractObserveSynchronousInputHandle ||
                        proof_operation==core::Intrinsic::AbstractRequireSynchronousHandle) {
                        if (args.size()!=1) fail(ins.span,"invalid native synchronous handle requirement");
                        native_synchronous_handle(state,frame,args[0],proof_operation,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireScopedSynchronousIo) {
                        if (!args.empty() || frame.abstract_scoped_synchronous_io_checked)
                            fail(ins.span,"scoped synchronous I/O requires one explicit pre-observation claim");
                        (void)require_scoped_synchronous_io(state,frame,frame.abstract_native_arguments,ins.span);
                        frame.abstract_scoped_synchronous_io_checked=true;
                    } else if (proof_operation==core::Intrinsic::AbstractRequireOutputCount) {
                        if (frame.abstract_observation || args.size()!=1 || !args[0].symbol ||
                            std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original){
                                return original.type==args[0].type && original.symbol==args[0].symbol;}))
                            fail(ins.span,"native output count requirement must designate an original argument before observation");
                        require_output_count(state,args[0],ins.span);
                        frame.abstract_count_outputs.insert(args[0].symbol);
                    } else if (proof_operation==core::Intrinsic::AbstractObserveTransferCount) {
                        if (!frame.abstract_observation || args.size()!=4 || !frame.abstract_count_outputs.contains(args[2].symbol))
                            fail(ins.span,"native transfer count requires checked original count output and native observation");
                        const auto writes=state.interval(args[3]);
                        if (!writes.exact() || (writes.low!=0 && writes.low!=1)) fail(ins.span,"native byte transfer direction must be established");
                        if (bool(writes.low)!=args[0].type.mutable_pointee()) fail(ins.span,"native byte transfer direction does not match buffer permission");
                        const auto range=std::pair{args[0].symbol,args[1].symbol};
                        if (!(writes.low?frame.abstract_byte_output_inputs:frame.abstract_byte_read_inputs).contains(range))
                            fail(ins.span,"native transfer count requires checked original byte buffer and requested count");
                        observe_transfer_count(state,args[0],args[1],args[2],writes.low==1,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireWritableBytes) {
                        if (frame.abstract_observation || args.size()!=2 || !args[0].symbol || !args[1].symbol)
                            fail(ins.span,"native writable byte requirement must precede observation");
                        for (const auto& value:args) if (std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original){return value.type==original.type && value.symbol==original.symbol;}))
                            fail(ins.span,"native writable byte requirement must designate original native arguments");
                        require_writable_bytes(state,args[0],args[1],ins.span);
                        frame.abstract_byte_output_inputs.emplace(args[0].symbol,args[1].symbol);
                    } else if (proof_operation==core::Intrinsic::AbstractObserveByteOutput) {
                        if (!frame.abstract_observation || args.size()!=3 || args[2].symbol!=frame.abstract_observation->symbol ||
                            !frame.abstract_byte_output_inputs.contains({args[0].symbol,args[1].symbol}))
                            fail(ins.span,"native byte output requires the checked original range and actual observed result");
                        observe_byte_output(state,args[0],args[1],args[2],ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractAcquireScalarResource || proof_operation==core::Intrinsic::AbstractRequireScalarResource ||
                        proof_operation==core::Intrinsic::AbstractReleaseScalarResource || proof_operation==core::Intrinsic::AbstractAccessScalarResource) {
                        native_scalar_resource(state,frame,*callee,args,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireThreadDpiContext) {
                        if (!exact_thread_dpi_context(fn) || frame.abstract_observation || frame.abstract_thread_dpi_context_checked ||
                            args.size()!=1 || frame.abstract_native_arguments.size()!=1 || !args[0].symbol ||
                            args[0].symbol!=frame.abstract_native_arguments[0].symbol || args[0].type!=frame.abstract_native_arguments[0].type)
                            fail(ins.span,"thread DPI context claim requires its exact original native provider input before observation");
                        require_thread_dpi_context(state,args,ins.span);
                        frame.abstract_thread_dpi_context_checked=true;
                    } else if (proof_operation==core::Intrinsic::AbstractRequireSystemArrowQuery) {
                        if (!exact_system_arrow_query(fn) || frame.abstract_observation || frame.abstract_system_arrow_query_checked ||
                            args.size()!=2 || frame.abstract_native_arguments.size()!=2 ||
                            !args[0].symbol || args[0].symbol!=frame.abstract_native_arguments[0].symbol || args[0].type!=frame.abstract_native_arguments[0].type ||
                            !args[1].symbol || args[1].symbol!=frame.abstract_native_arguments[1].symbol || args[1].type!=frame.abstract_native_arguments[1].type)
                            fail(ins.span,"system-arrow query claim requires its exact original native provider inputs before observation");
                        require_system_arrow_query(state,args,ins.span);
                        frame.abstract_system_arrow_query_checked=true;
                    } else if (proof_operation==core::Intrinsic::AbstractReadCString || proof_operation==core::Intrinsic::AbstractRequireNonretainingCStringRead) {
                        if (proof_operation==core::Intrinsic::AbstractRequireNonretainingCStringRead && !exact_nonretaining_strlen(fn))
                            fail(ins.span,"nonretaining C string read requires its exact ordered native observation and closed effect provider");
                        if (args.size()!=1 || frame.abstract_observation) fail(ins.span,"string read requirement must precede native observation");
                        bool original=false;
                        for (usize index=0;index<frame.abstract_native_arguments.size();++index) {
                            const auto& argument=frame.abstract_native_arguments[index];
                            if (argument.type==args[0].type && compare(state,K::punc_equalequal,argument,args[0]).value_or(false)) {
                                original=true;frame.abstract_string_inputs.push_back(index);
                            }
                        }
                        if (!original) fail(ins.span,"string read must designate an original native argument");
                        (void)read_string(state,args[0],ins.span);
                        if (args[0].address.kind==AddressKind::Region) {
                            auto& region=state.regions.at(args[0].address.region);
                            if (region.terminated_string) region.terminated_string->preserve_frame=frame.id;
                        }
                    } else if (proof_operation==core::Intrinsic::AbstractObserveCStringLength) {
                        if (!frame.abstract_observation || args.size()!=2 || args[1].type!=frame.abstract_observation->type ||
                            args[1].symbol!=frame.abstract_observation->symbol)
                            fail(ins.span,"string length guarantee requires the actual observed native result");
                        const bool checked=std::any_of(frame.abstract_string_inputs.begin(),frame.abstract_string_inputs.end(),[&](usize index) {
                            const auto& argument=frame.abstract_native_arguments[index];
                            return argument.type==args[0].type && compare(state,K::punc_equalequal,argument,args[0]).value_or(false);
                        });
                        if (!checked) fail(ins.span,"string length guarantee requires a pre-observation read of its native input");
                        observe_cstring_length(state,args[0],args[1],ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractObserveBorrowedValue) {
                        if (!frame.abstract_observation || args.size()!=1 || args[0].type!=frame.abstract_observation->type ||
                            args[0].address.kind!=AddressKind::Region || args[0].address.region!=frame.abstract_observation->address.region ||
                            args[0].address.offset_symbol || !args[0].address.offset.exact() || args[0].address.offset.low!=0)
                            fail(ins.span,"borrowed value guarantee requires the observed native return address");
                        observe_borrowed_value(state,args[0],ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractObserveCString) {
                        if (!frame.abstract_observation || (args.size()!=1 && args.size()!=3) ||
                            args[0].type!=frame.abstract_observation->type || args[0].address.kind!=AddressKind::Region ||
                            args[0].address.region!=frame.abstract_observation->address.region ||
                            args[0].address.offset_symbol || !args[0].address.offset.exact() || args[0].address.offset.low!=0)
                            fail(ins.span,"string guarantee requires the observed native return address");
                        observe_cstring(state,args[0],args,ins.span);
                    } else if (proof_operation==core::Intrinsic::AbstractReadTerminatedElements ||
                        proof_operation==core::Intrinsic::AbstractRequireWritableTerminatedElements ||
                        proof_operation==core::Intrinsic::AbstractObserveTerminatedMutation) {
                        const auto matches=[&](const Value& a,const Value& b) {
                            return a.type==b.type && (a.symbol==b.symbol || compare(state,K::punc_equalequal,a,b).value_or(false));
                        };
                        if (args.size()!=1) fail(ins.span,"invalid native terminated element arguments");
                        if (proof_operation==core::Intrinsic::AbstractObserveTerminatedMutation) {
                            if (!frame.abstract_observation) fail(ins.span,"terminated mutation requires native observation first");
                            const auto found=std::find_if(frame.abstract_terminated_writes.begin(),frame.abstract_terminated_writes.end(),[&](const auto& range) {return matches(range.first,args[0]);});
                            if (found==frame.abstract_terminated_writes.end()) fail(ins.span,"terminated mutation requires a checked original writable native argument");
                            observe_terminated_mutation(state,args[0],found->second,ins.span);
                        } else {
                            if (frame.abstract_observation || !std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const Value& arg){return matches(arg,args[0]);}))
                                fail(ins.span,"terminated requirement must designate an original native argument before observation");
                            const bool write=proof_operation==core::Intrinsic::AbstractRequireWritableTerminatedElements;
                            const auto end=require_terminated_elements(state,args[0],write,ins.span);
                            for (const auto& range:write?frame.abstract_terminated_reads:frame.abstract_terminated_writes)
                                require_native_disjoint(state,args[0],range.first,ins.span);
                            for (const auto& range:write?frame.abstract_element_reads:frame.abstract_element_writes) {
                                const auto count=state.interval(range.second);
                                if (!count.exact() || count.low!=0) require_native_disjoint(state,args[0],range.first,ins.span);
                            }
                            (write?frame.abstract_terminated_writes:frame.abstract_terminated_reads).emplace_back(args[0],end);
                        }
                    } else if (proof_operation==core::Intrinsic::AbstractRequireDefaultAlignedCrtAllocation ||
                        proof_operation==core::Intrinsic::AbstractRequireDefaultAlignedCrtRelease) {
                        const bool releasing=proof_operation==core::Intrinsic::AbstractRequireDefaultAlignedCrtRelease;
                        if (!exact_default_aligned_crt_effect(fn,releasing) || frame.abstract_observation || frame.abstract_aligned_crt_checked ||
                            args.size()!=frame.abstract_native_arguments.size())
                            fail(ins.span,"aligned CRT effect requires its exact original native observation");
                        for (usize index=0;index<args.size();++index) {
                            const auto& original=frame.abstract_native_arguments[index];
                            if (args[index].type!=original.type || !compare(state,K::punc_equalequal,args[index],original).value_or(false))
                                fail(ins.span,"aligned CRT effect requires original allocation or release arguments");
                        }
                        if (!releasing) require_default_aligned_crt_effect(state,args,false,ins.span);
                        frame.abstract_aligned_crt_checked=true;frame.abstract_aligned_crt_release=releasing;
                    } else if (proof_operation==core::Intrinsic::AbstractRequireNonretainingUtf8Conversion) {
                        if (!exact_nonretaining_utf8_conversion(fn) || frame.abstract_observation || frame.abstract_utf8_conversion_checked ||
                            args.size()!=frame.abstract_native_arguments.size())
                            fail(ins.span,"UTF-8 conversion effect requires its supported original native observation");
                        for (usize index=0;index<args.size();++index) {
                            const auto& original=frame.abstract_native_arguments[index];
                            if (args[index].type!=original.type || !compare(state,K::punc_equalequal,args[index],original).value_or(false))
                                fail(ins.span,"UTF-8 conversion effect must designate the exact original native arguments");
                        }
                        require_nonretaining_utf8_conversion(state,args,ins.span);
                        frame.abstract_element_reads.emplace_back(args[2],args[3]);
                        frame.abstract_element_writes.emplace_back(args[4],args[5]);
                        frame.abstract_utf8_conversion_checked=true;
                    } else if (proof_operation==core::Intrinsic::AbstractReadElements ||
                        proof_operation==core::Intrinsic::AbstractRequireWritableElements ||
                        proof_operation==core::Intrinsic::AbstractObserveElementOutput) {
                        const auto matches=[&](const Value& a,const Value& b) {
                            return a.type==b.type && (a.symbol==b.symbol || compare(state,K::punc_equalequal,a,b).value_or(false));
                        };
                        const auto original=[&](const Value& a) {
                            return std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const Value& b){return matches(a,b);});
                        };
                        if (proof_operation==core::Intrinsic::AbstractObserveElementOutput) {
                            if (args.size()!=4 || !frame.abstract_observation || args[2].type!=frame.abstract_observation->type ||
                                args[2].symbol!=frame.abstract_observation->symbol)
                                fail(ins.span,"element output requires the actual observed native count");
                            const auto query=state.interval(args[3]);
                            if (!query.exact() || (query.low!=0 && query.low!=1)) fail(ins.span,"element output query mode must be established");
                            if (!std::any_of(frame.abstract_element_writes.begin(),frame.abstract_element_writes.end(),[&](const auto& range) {
                                return matches(range.first,args[0]) && matches(range.second,args[1]);
                            })) fail(ins.span,"element output must designate a checked native destination and capacity");
                            if (frame.abstract_utf8_conversion_checked) {
                                const auto& original=frame.abstract_native_arguments;
                                const auto capacity=state.interval(original[5]);
                                if (frame.abstract_utf8_conversion_observed || !matches(args[0],original[4]) || !matches(args[1],original[5]) ||
                                    (query.low==1)!=(capacity.exact() && capacity.low==0))
                                    fail(ins.span,"UTF-8 conversion must observe its exact output and actual query mode once");
                                frame.abstract_utf8_conversion_observed=true;
                            }
                            observe_element_output(state,args[0],args[1],args[2],query.low==1,ins.span);
                        } else {
                            if (args.size()!=2 || frame.abstract_observation || !original(args[0]) || !original(args[1]))
                                fail(ins.span,"counted element requirement must designate original native arguments before observation");
                            const bool write=proof_operation==core::Intrinsic::AbstractRequireWritableElements;
                            require_native_elements(state,args[0],args[1],write,ins.span);
                            const auto empty=[&](const Value& count){const auto r=state.interval(count);return r.exact() && r.low==0;};
                            if (!empty(args[1])) for (const auto& range:write?frame.abstract_element_reads:frame.abstract_element_writes) {
                                if (empty(range.second)) continue;
                                require_native_disjoint(state,args[0],range.first,ins.span);
                            }
                            if (!empty(args[1])) for (const auto& range:write?frame.abstract_terminated_reads:frame.abstract_terminated_writes)
                                require_native_disjoint(state,args[0],range.first,ins.span);
                            (write?frame.abstract_element_writes:frame.abstract_element_reads).emplace_back(args[0],args[1]);
                        }
                    } else if (proof_operation==core::Intrinsic::AbstractReadBytes) {
                        if (args.size()!=2) fail(ins.span,"invalid native byte read arguments");
                        if (frame.abstract_observation) fail(ins.span,"read requirement must precede native observation");
                        require_read_bytes(state,args[0],args[1],ins.span);
                        const auto original=[&](const Value& value) {
                            return value.symbol && std::any_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& argument){
                                return value.type==argument.type && value.symbol==argument.symbol;
                            });
                        };
                        if (original(args[0]) && original(args[1])) frame.abstract_byte_read_inputs.emplace(args[0].symbol,args[1].symbol);
                    } else if (proof_operation==core::Intrinsic::AbstractRequireOutput) {
                        if (frame.abstract_observation || args.size()!=1 || !args[0].symbol ||
                            std::none_of(frame.abstract_native_arguments.begin(),frame.abstract_native_arguments.end(),[&](const auto& original) {
                                return original.type==args[0].type && original.symbol==args[0].symbol;
                            })) fail(ins.span,"native output requirement must designate an original argument before observation");
                        observe_native_output(state,args[0],std::nullopt,ins.span);
                    } else {
                        if (args.size()!=2 || !frame.abstract_observation) fail(ins.span,"output effect requires native observation first");
                        const auto initialized=state.interval(args[1]);
                        if (!initialized.exact() || (initialized.low!=0 && initialized.low!=1))
                            fail(ins.span,"output initialization outcome must be established on this path");
                        bool original=false;
                        for (const auto& argument:frame.abstract_native_arguments)
                            if (argument.type==args[0].type && compare(state,K::punc_equalequal,argument,args[0]).value_or(false)) original=true;
                        if (!original) fail(ins.span,"output effect must designate an original native argument");
                        observe_native_output(state,args[0],initialized.low==1,ins.span);
                        const auto pointed=Type{args[0].type.class_type};
                        if (args[0].symbol && scalar(pointed) && integer_width(builtin(pointed),program.target_layout.pointer_size)) {
                            if (initialized.low==1) frame.abstract_initialized_outputs.insert(args[0].symbol);
                            else frame.abstract_initialized_outputs.erase(args[0].symbol);
                        }
                    }
                    point(fn,state,frame,ins,true);
                    continue;
                }
                const bool proof_helper=callee->abstract_contract && !callee->external;
                if (fn.abstract_contract && target!=fn.id && !proof_helper && !closed_scalar_function(*callee))
                    fail(ins.span,"abstract contract helper is outside the initial proof model: requires a closed scalar function or proof helper");
                if (fn.abstract_contract && fn.external && target==fn.id) {
                    if (frame.abstract_observation || args.size() != frame.arguments.size())
                        fail(ins.span,"abstract contract requires exactly one observation of its own native call");
                    for (usize argument=0;argument<args.size();++argument)
                        if (args[argument].type != frame.arguments[argument].type ||
                            !compare(state,K::punc_equalequal,args[argument],frame.arguments[argument]).value_or(false))
                            fail(ins.span,"abstract contract observes different arguments than the native call");
                    if (frame.abstract_module_isolated) {
                        require_module_loader_isolation(state,ins.span);
                        require_module_loader_arguments(state,frame,args,ins.span);
                        state.quantified_read_ok=false;
                    }
                    expire_native_borrows(state,frame.id,0,ins.span);
                    // Thread creation transfers its original context to a
                    // checked child. Do not mark the creation itself as an
                    // earlier unknown native exposure.
                    const bool spawn_model=std::any_of(fn.blocks.begin(),fn.blocks.end(),[&](const auto& block) {
                        return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& operation) {
                            if (operation.kind!=I::Kind::Call || !operation.callee) return false;
                            const auto* intrinsic=program.find(operation.callee);
                            return intrinsic && intrinsic->function_abi==core::intrinsic_binding &&
                                core::find_intrinsic(identifiers.find(intrinsic->name))==core::Intrinsic::AbstractThreadSpawn;
                        });
                    });
                    // The explicit loader isolation claim permits only
                    // checked nonretained terminated inputs and opaque module
                    // lease tokens. It cannot expose new Cinnabar storage.
                    const bool nonretaining_strlen=exact_nonretaining_strlen(fn);
                    if (nonretaining_strlen) {
                        if (std::find(frame.abstract_string_inputs.begin(),frame.abstract_string_inputs.end(),0)==frame.abstract_string_inputs.end())
                            fail(ins.span,"native strlen requires its original checked string before observation");
                        (void)read_string(state,args[0],ins.span);
                    }
                    const bool nonretaining_utf8=exact_nonretaining_utf8_conversion(fn);
                    if (nonretaining_utf8) {
                        if (!frame.abstract_utf8_conversion_checked) fail(ins.span,"native UTF-8 conversion requires its explicit checked effect before observation");
                        require_nonretaining_utf8_conversion(state,args,ins.span);
                    }
                    const bool exact_aligned_alloc=exact_default_aligned_crt_effect(fn,false),exact_aligned_free=exact_default_aligned_crt_effect(fn,true);
                    if (exact_aligned_alloc || exact_aligned_free) {
                        if (!frame.abstract_aligned_crt_checked || frame.abstract_aligned_crt_release!=exact_aligned_free)
                            fail(ins.span,"aligned CRT native operation requires its explicit checked effect before observation");
                        require_default_aligned_crt_effect(state,args,frame.abstract_aligned_crt_release,ins.span);
                    }
                    const bool nonretaining_fill=exact_nonretaining_memset(fn);
                    if (nonretaining_fill) {
                        if (!frame.abstract_nonretaining_fill_checked || frame.abstract_nonretaining_fill_result)
                            fail(ins.span,"native fill requires its explicit checked effect before observation");
                        // Perform the existing checked representation write at
                        // the actual native observation. It proves lifetime,
                        // writable range, permitted byte representations and
                        // interference before this effect becomes available.
                        // The post claim binds only the observed result; it
                        // must never apply a duplicate write.
                        Primitive fill_effect;fill_effect.kind=Primitive::Kind::Fill;fill_effect.address_parameter=0;
                        fill_effect.source_parameter=1;fill_effect.extent_parameter=2;
                        guard_native_stack(ins.span);
                        auto outcomes=apply_primitive(fn,fill_effect,std::move(state),args,frame.id,ins.span);
                        if (outcomes.size()!=1 || outcomes.front().terminated) fail(ins.span,"nonretaining fill must have a single checked returning state");
                        auto outcome=std::move(outcomes.front());state=std::move(outcome.state());
                        frame.abstract_nonretaining_fill_result=std::move(outcome.result);
                    }
                    // The exact Windows default CRT release has just proved its
                    // actual backing and base identity. Its checked post-removal
                    // still invalidates the resource; no new native alias is retained.
                    const bool nonretaining_aligned_crt=exact_aligned_free || (exact_aligned_alloc && !state.native_window_classes.empty());
                    // A checked predefined system resource ordinal is a
                    // native input token, not an unknown caller address.
                    // The explicit provider claim covers only this actual
                    // system-arrow query; it does not mint memory or clear
                    // earlier escape/observer flags. Other native calls,
                    // including ones in the same abstract body, remain
                    // subject to ordinary native interference tracking.
                    const bool system_arrow=frame.abstract_system_arrow_query_checked && exact_system_arrow_query(fn);
                    if (system_arrow) require_system_arrow_query(state,args,ins.span);
                    const bool dpi_context=frame.abstract_thread_dpi_context_checked && exact_thread_dpi_context(fn);
                    if (dpi_context) require_thread_dpi_context(state,args,ins.span);
                    // The isolated queue seed is an explicit scoped native
                    // output contract. Recheck its exact preflight at the
                    // actual self observation; nothing about a preceding
                    // claim alone can excuse newly escaped callbacks or
                    // storage. The matching post claim forgets all native
                    // MSG output values. Foreign hooks must obey the
                    // scoped output contract, not retain this stack slot.
                    const bool isolated_queue_seed=frame.abstract_isolated_queue_seed_checked;
                    if (isolated_queue_seed) {
                        if (args.size()!=5 || !args[0].symbol || frame.abstract_native_arguments.size()!=5 ||
                            args[0].symbol!=frame.abstract_native_arguments[0].symbol || args[0].type!=frame.abstract_native_arguments[0].type ||
                            args[0].address.kind!=AddressKind::Region || args[0].address.sum_member || args[0].address.offset_symbol ||
                            !args[0].address.offset.exact() || args[0].address.offset.low!=0 ||
                            args[0].address.region!=frame.abstract_native_arguments[0].address.region)
                            fail(ins.span,"isolated queue seed requires its exact original stack MSG at native observation");
                        frame.abstract_isolated_queue_seed_checked=false;
                        auto outcomes=native_window_class_operation(std::move(state),frame,fn,
                            core::Intrinsic::AbstractRequireIsolatedWindowQueueSeed,std::vector<Value>{args[0]},ins.span);
                        if (outcomes.size()!=1 || outcomes.front().terminated || !frame.abstract_isolated_queue_seed_checked)
                            fail(ins.span,"isolated queue seed did not preserve its checked scoped output preflight");
                        state=std::move(outcomes.front().state());
                    }
                    std::optional<ScopedIo> scoped_io;
                    if (frame.abstract_scoped_synchronous_io_checked)
                        scoped_io=require_scoped_synchronous_io(state,frame,args,ins.span);
                    if (!spawn_model && !frame.abstract_module_isolated && !nonretaining_strlen && !nonretaining_utf8 && !nonretaining_aligned_crt && !nonretaining_fill && !system_arrow && !dpi_context && !isolated_queue_seed && !scoped_io)
                        expose_native_arguments(state,args);
                    Value observed;
                    observed.type=fn.return_type;
                    observed.range=numeric_type_range(fn.return_type);
                    if (fn.return_type.pointer_depth) {
                        const auto id=state.fresh();
                        Region region;
                        region.kind=RegionKind::External;
                        region.owner_frame=frame.id;
                        region.requires_explicit_backing=true;
                        region.native_thread_dpi_context=dpi_context;
                        // Observing a native address is not proof of backing
                        // storage, and creates no constructed object.
                        state.regions.emplace(id,std::move(region));
                        observed.address={AddressKind::Region,id,{0,0}};
                    }
                    observed=state.remember(std::move(observed));
                    frame.abstract_observation=observed;
                    assign(frame,ins.result,std::move(observed));
                    state.effects.push_back("observe native result in abstract contract");
                    if (scoped_io==ScopedIo::FileMode) {
                        // This exact synchronous query has completed before
                        // returning. STATUS_PENDING is not an ordinary error
                        // of this scoped observation. Exclude only that one
                        // value, preserving every other possible NTSTATUS.
                        constexpr i64 pending_status=0x103;
                        const auto& status=*frame.abstract_observation;
                        const auto range=state.interval(status);
                        if (!range.bounded() || range.low>=pending_status || range.high<=pending_status)
                            fail(ins.span,"unexpected numeric domain for scoped synchronous file-mode status");
                        auto upper=state;
                        upper.set_interval(status.symbol,{pending_status+1,range.high});
                        state.set_interval(status.symbol,{range.low,pending_status-1});
                        ++paths;
                        point(fn,upper,frame,ins,true);
                        queue_resume(Resume{std::move(upper),frame,block_id,index+1});
                    }
                    point(fn,state,frame,ins,true);
                    continue;
                }
                // Only the synthetic closed runner marks these call boundaries.
                // All pre-existing live identities (ancestors, their resources,
                // and global state) belong to the incoming test environment.
                const bool preserve = fn.id==test_entry && preserving_tests.contains(target.index());
                std::optional<PreservationSnapshot> before;
                if (preserve) before=capture_preservation(state);
                std::vector<Outcome> outcomes;
                if (proof_helper) {
                    if (!fn.abstract_contract || !ins.boolean || args.size()!=callee->parameters.size() || callee->blocks.empty() ||
                        std::find(call_stack.begin(),call_stack.end(),target)!=call_stack.end())
                        fail(ins.span,"abstract proof helper requires a finite lexical abstract calling context");
                    for (usize index=0;index<args.size();++index) if (args[index].type!=callee->parameters[index].type)
                        fail(ins.span,"abstract proof helper argument type does not match its declaration");
                    Frame helper;
                    // The native observation and ownership/effect context
                    // belongs to the enclosing abstract body, never to a
                    // second native call. Local SSA bindings stay separate.
                    helper.id=frame.id;helper.arguments=args;
                    helper.abstract_native_arguments=frame.abstract_native_arguments;
                    helper.abstract_native_field_values=frame.abstract_native_field_values;
                    helper.abstract_observation=frame.abstract_observation;
                    helper.abstract_call_site=frame.abstract_call_site;
                    helper.abstract_branch_origins=frame.abstract_branch_origins;
                    helper.abstract_string_inputs=frame.abstract_string_inputs;
                    helper.abstract_resource_requirements=frame.abstract_resource_requirements;
                    helper.abstract_byte_output_inputs=frame.abstract_byte_output_inputs;
                    helper.abstract_byte_read_inputs=frame.abstract_byte_read_inputs;
                    helper.abstract_count_outputs=frame.abstract_count_outputs;
                    helper.abstract_initialized_outputs=frame.abstract_initialized_outputs;
                    helper.abstract_owned_handle_outputs=frame.abstract_owned_handle_outputs;
                    helper.abstract_opaque_storage_inputs=frame.abstract_opaque_storage_inputs;
                    helper.abstract_opaque_lifetime_inputs=frame.abstract_opaque_lifetime_inputs;
                    helper.abstract_handle_array_inputs=frame.abstract_handle_array_inputs;
                    helper.abstract_element_reads=frame.abstract_element_reads;
                    helper.abstract_element_writes=frame.abstract_element_writes;
                    helper.abstract_terminated_reads=frame.abstract_terminated_reads;
                    helper.abstract_terminated_writes=frame.abstract_terminated_writes;
                    helper.abstract_thread_transition=frame.abstract_thread_transition;
                    helper.abstract_thread_guarded=frame.abstract_thread_guarded;
                    check_call_inputs(*callee,state,args,ins.span);
                    call_stack.push_back(target);
                    struct PopHelper { std::vector<Function::ID>& stack;~PopHelper(){stack.pop_back();} } pop_helper{call_stack};
                    guard_native_stack(ins.span);
                    outcomes=execute(*callee,std::move(state),std::move(helper),callee->blocks.front().id,0);
                    if (outcomes.empty()) fail(ins.span,"abstract proof helper has no returning proof path");
                } else {
                    guard_native_stack(ins.span);
                    outcomes=call(*callee,std::move(state),args,frame.id,ins.span);
                }
                const auto import_helper_context=[&](Frame& caller,Outcome& outcome) {
                    if (!proof_helper) return;
                    if (outcome.terminated || !outcome.abstract_helper_context) fail(ins.span,"abstract proof helper cannot terminate or lose its lexical context");
                    auto context=std::move(*outcome.abstract_helper_context);
                    caller.abstract_branch_origins=std::move(context.branch_origins);
                    caller.abstract_native_field_values=std::move(context.native_field_values);
                    caller.abstract_string_inputs=std::move(context.string_inputs);
                    caller.abstract_resource_requirements=std::move(context.resource_requirements);
                    caller.abstract_byte_output_inputs=std::move(context.byte_output_inputs);
                    caller.abstract_byte_read_inputs=std::move(context.byte_read_inputs);
                    caller.abstract_count_outputs=std::move(context.count_outputs);
                    caller.abstract_initialized_outputs=std::move(context.initialized_outputs);
                    caller.abstract_owned_handle_outputs=std::move(context.owned_handle_outputs);
                    caller.abstract_opaque_storage_inputs=std::move(context.opaque_storage_inputs);
                    caller.abstract_opaque_lifetime_inputs=std::move(context.opaque_lifetime_inputs);
                    caller.abstract_handle_array_inputs=std::move(context.handle_array_inputs);
                    caller.abstract_element_reads=std::move(context.element_reads);
                    caller.abstract_element_writes=std::move(context.element_writes);
                    caller.abstract_terminated_reads=std::move(context.terminated_reads);
                    caller.abstract_terminated_writes=std::move(context.terminated_writes);
                    caller.abstract_thread_transition=context.thread_transition;
                    caller.abstract_thread_guarded=context.thread_guarded;
                };
                if (before) for (auto& outcome:outcomes) {
                    if (outcome.terminated) fail(ins.span,"shared harness test does not return control to restore its incoming state");
                    check_preservation(outcome.state(),*before,ins.span);
                }
                if (!frame.harness_snapshots.empty())
                    for (const auto& outcome:outcomes) if (outcome.terminated)
                        fail(ins.span,"nested harness does not return control for teardown and state restoration");
                if (outcomes.empty()) goto next_path;
                if (outcomes.size() == 1 && !outcomes.front().terminated) {
                    import_helper_context(frame,outcomes.front());
                    state = std::move(outcomes.front().state());
                    assign(frame,ins.result,std::move(outcomes.front().result));
                    point(fn,state,frame,ins,true);
                    continue;
                }
                // Push in reverse so the original outcome order, including
                // terminated outcomes and proof-report points, is preserved.
                for (auto at=outcomes.rbegin();at!=outcomes.rend();++at) {
                    if (proof_helper && at->terminated) fail(ins.span,"abstract proof helper cannot terminate its caller");
                    if (at->terminated) queue_outcome(std::move(*at));
                    else {
                        auto resumed=frame;import_helper_context(resumed,*at);
                        queue_resume(Resume{std::move(at->path),std::move(resumed),block_id,index+1,&ins,std::move(at->result)});
                    }
                }
                goto next_path;
            }
            if (fn.abstract_contract && ins.kind==I::Kind::Load) {
                const auto pointer=lookup(frame,ins.arguments.front());
                const auto local=pointer.address.kind==AddressKind::Region &&
                    state.regions.at(pointer.address.region).kind==RegionKind::Stack &&
                    state.regions.at(pointer.address.region).owner_frame==frame.id;
                const auto field=!frame.abstract_observation && pointer.symbol && frame.abstract_native_field_addresses.contains(pointer.symbol);
                if (!local && !field && (!frame.abstract_observation || !pointer.symbol ||
                    !frame.abstract_initialized_outputs.contains(pointer.symbol) ||
                    ins.type.pointer_depth || ins.type.reference_access ||
                    !integer_width(builtin(ins.type),program.target_layout.pointer_size)))
                    fail(ins.span,"abstract native read requires an original scalar output successfully observed on this path");
            }
            instruction(fn,ins,state,frame);
            point(fn,state,frame,ins,true);
        }
        const auto& term = block.terminator;
        switch (term.kind) {
        case Term::Kind::Return: {
            if (fn.abstract_contract && !fn.external) {
                if (term.value) fail(term.span,"abstract proof helper cannot return a value");
                AbstractHelperContext context{std::move(frame.abstract_branch_origins),std::move(frame.abstract_native_field_values),std::move(frame.abstract_string_inputs),
                    std::move(frame.abstract_resource_requirements),std::move(frame.abstract_byte_output_inputs),
                    std::move(frame.abstract_byte_read_inputs),std::move(frame.abstract_count_outputs),std::move(frame.abstract_initialized_outputs),std::move(frame.abstract_owned_handle_outputs),
                    std::move(frame.abstract_opaque_storage_inputs),std::move(frame.abstract_opaque_lifetime_inputs),std::move(frame.abstract_handle_array_inputs),
                    std::move(frame.abstract_element_reads),std::move(frame.abstract_element_writes),
                    std::move(frame.abstract_terminated_reads),std::move(frame.abstract_terminated_writes),
                    frame.abstract_thread_transition,frame.abstract_thread_guarded};
                complete_outcome({std::move(state),{},false,term.span,std::move(context)});
                goto next_path;
            }
            if (fn.abstract_contract) {
                if (!frame.abstract_observation)
                    fail(term.span,"abstract contract returned without observing its native call");
                if (frame.abstract_nonretaining_fill_checked && !frame.abstract_nonretaining_fill_observed)
                    fail(term.span,"native fill returned without observing its actual checked write result");
                if (frame.abstract_aligned_crt_checked) {
                    const auto& pointer=frame.abstract_aligned_crt_release?frame.abstract_native_arguments[0]:*frame.abstract_observation;
                    const bool null=state.observed_address_kind(pointer.address)==AddressKind::Null;
                    if (frame.abstract_aligned_crt_transition==null)
                        fail(term.span,"aligned CRT operation must correlate its actual nonnull observation with exactly one backing transition");
                }
                if (frame.abstract_utf8_conversion_checked && !frame.abstract_utf8_conversion_observed)
                    fail(term.span,"native UTF-8 conversion returned without observing its actual output representation");
                if (frame.abstract_isolated_queue_seed_checked && !frame.abstract_isolated_queue_seed_observed)
                    fail(term.span,"isolated native queue seed returned without forgetting its actual native output representation");
                if ((frame.abstract_window_registration || frame.abstract_window_class_token) && !frame.abstract_window_class_transition)
                    fail(term.span,"window-class native contract returned without correlating its actual observed status and retained callback transition");
                if (term.value) {
                    auto returned=lookup(frame,term.value);
                    if (returned.type != frame.abstract_observation->type ||
                        !compare(state,K::punc_equalequal,returned,*frame.abstract_observation).value_or(false))
                        fail(term.span,"abstract contract must return the observed native result, not replace it");
                }
            }
            if (!frame.harness_snapshots.empty()) fail(term.span,"nested harness has an outstanding restoration boundary");
            auto returned=lookup(frame,term.value);
            if (fn.abstract_contract && returned.type.pointer_depth && frame.abstract_observation &&
                returned.symbol==frame.abstract_observation->symbol && state.symbols.contains(returned.symbol)) {
                // The native representation contract may constrain the observed
                // result's provenance to an existing destination. No fresh
                // allocation or replacement of its observation is involved.
                const auto& constrained=state.symbols.at(returned.symbol);
                if (constrained.type==returned.type && constrained.address.region!=returned.address.region)
                    returned=constrained;
            }
            complete_outcome({std::move(state),std::move(returned),false,term.span});
            goto next_path;
        }
        case Term::Kind::Terminate:
            if (!frame.harness_snapshots.empty()) fail(term.span,"nested harness terminated before restoring the incoming state");
            complete_outcome({std::move(state),{},true,term.span});
            goto next_path;
        case Term::Kind::Unreachable:
            if (fn.abstract_contract && term.abstract_diagnostic) {
                try { fail(term.span,"abstract contract rejected this calling context: " + *term.abstract_diagnostic); }
                catch (Failure& failure) {
                    for (const auto& origin : frame.abstract_branch_origins)
                        failure.error.add_label(origin,"abstract field fact established here");
                    throw;
                }
            }
            // Unreachable is a compiler assertion, not a way to make an
            // unknown path disappear from the proof.
            fail(term.span,"reachable path reaches an unproved unreachable terminator");
        case Term::Kind::Branch: block_id=term.target; begin=0; break;
        case Term::Kind::ConditionalBranch: {
            auto condition = lookup(frame,term.condition);
            // The real header (including a size() call, if present) has
            // just executed. Use only its actual exact compared values.
            // Nondecrease/unknown disables further finite traversal on
            // this path; the ordinary proof remains intact either way.
            const auto header=block_id.index();
            const auto visits=frame.visits.at(header);
            if (visits>=2 && exact_rank_context(state)) {
                auto progress=frame.exact_loop_rank.find(header);
                const auto* body=(progress==frame.exact_loop_rank.end() || progress->second)?
                    exact_loop_body(header):nullptr;
                if (body) {
                    const auto& cmp=block.instructions.back();
                    const bool ascending=cmp.operation==K::punc_lchevron;
                    // The actual strict unsigned comparison establishes the
                    // orientation; a descending counter uses the symmetric
                    // mathematical difference. No symbolic or wrapped rank.
                    const auto lower=state.interval(lookup(frame,cmp.arguments[ascending?0:1]));
                    const auto upper=state.interval(lookup(frame,cmp.arguments[ascending?1:0]));
                    const auto observed=state.interval(condition);
                    if (observed.exact() && !observed.low) {
                        // This is the actual checked exit, not an
                        // inferred termination or a manufactured state.
                        frame.exact_loop_rank.insert_or_assign(header,std::nullopt);
                    } else if (observed.exact() && observed.low && lower.exact() && upper.exact() &&
                        lower.low>=0 && upper.low>lower.low &&
                        (progress==frame.exact_loop_rank.end() || upper.low-lower.low<*progress->second)) {
                        const auto remaining=upper.low-lower.low;
                        if (progress!=frame.exact_loop_rank.end())
                            // Only the statically verified DAG gets fresh
                            // per-iteration visit accounting; no effects,
                            // symbols, capabilities or paths are dropped.
                            for (auto node:*body) frame.visits.erase(node);
                        frame.exact_loop_rank.insert_or_assign(header,remaining);
                    } else {
                        frame.exact_loop_rank.insert_or_assign(header,std::nullopt);
                        if (visits>64) fail(term.span,
                            "concrete finite loop rank is no longer exact and strictly decreasing; no proof was established");
                    }
                }
            }
            if (fn.abstract_contract && frame.abstract_observation && condition.condition &&
                (condition.condition->left==frame.abstract_observation->symbol || condition.condition->right==frame.abstract_observation->symbol))
                frame.abstract_thread_guarded=true;
            // Ask the same interval predicate used by assume() before forking
            // a complete proof state. On an exact condition assume() does
            // not mutate facts, record requirements, or add path assumptions.
            if (const auto known=state.interval(condition); known.exact()) {
                if (fn.abstract_contract && condition.abstract_origin.file)
                    frame.abstract_branch_origins.push_back(condition.abstract_origin);
                if (!known.low && visits>=2 && exact_rank_context(state)) {
                    if (const auto* body=closed_loop_body(header)) {
                        // This false edge is an actual checked exit, not a
                        // speculative induction outcome. The next true
                        // entry must execute every source instruction anew.
                        frame.visits.erase(header);
                        frame.exact_loop_rank.erase(header);
                        for (auto node:*body) frame.visits.erase(node);
                    }
                }
                block_id=known.low!=0 ? term.target : term.alternate_target;
                begin=0;
                break;
            }
            auto left = state;
            const bool yes = assume(left,condition,true,term.span);
            const bool no = assume(state,condition,false,term.span);
            if (yes && no) {
                // A native conditional guarantee must carry the actual
                // status correlation back to its caller. An interior
                // disequality is not representable by one interval; split
                // only a bounded abstract contract or speculative closed
                // scalar partition into the two disjoint ranges. Ordinary
                // caller exploration need not split this way.
                if ((fn.abstract_contract || scalar_partition_probe_depth) && condition.condition) {
                    const auto relation=*condition.condition;
                    if (relation.operation==K::punc_equalequal || relation.operation==K::punc_exclamationequal) {
                        auto& excluded=relation.operation==K::punc_equalequal ? state : left;
                        const auto excluded_target=relation.operation==K::punc_equalequal ? term.alternate_target : term.target;
                        auto value=excluded.symbols.at(relation.left), constant=excluded.symbols.at(relation.right);
                        if (excluded.interval(value).exact()) std::swap(value,constant);
                        const auto range=excluded.interval(value), exact=excluded.interval(constant);
                        const auto type=builtin(value.type);
                        const auto width=program.target_layout.pointer_size;
                        if (!value.type.pointer_depth && !constant.type.pointer_depth && value.symbol &&
                            integer_width(type,width) && !wide_integer(type,width) && range.bounded() && exact.exact() &&
                            range.low<exact.low && exact.low<range.high) {
                            auto upper=excluded;
                            upper.set_interval(value.symbol,{exact.low+1,range.high});
                            excluded.set_interval(value.symbol,{range.low,exact.low-1});
                            ++paths;
                            queue_resume(Resume{std::move(upper),frame,excluded_target,0});
                        }
                    }
                }
                ++paths;
                queue_resume(Resume{std::move(state),frame,term.alternate_target,0});
                state=std::move(left);
                block_id=term.target;
                begin=0;
                break;
            }
            if (!yes && !no) goto next_path;
            if (yes) { state=std::move(left); block_id=term.target; }
            else block_id=term.alternate_target;
            begin=0; break;
        }
        default: fail(term.span,"unterminated state graph");
        }
        }
        continue;

    next_path:
        // A terminated call outcome is an ordered leaf, not a resumption.
        while (!pending.empty() && std::holds_alternative<Outcome>(pending.back())) {
            completed.push_back(std::move(std::get<Outcome>(pending.back())));
            pending.pop_back();
        }
        if (pending.empty()) return completed;
        auto& next=std::get<Resume>(pending.back());
        state=std::move(next.path.get());
        frame=std::move(next.frame);
        block_id=next.block;
        begin=next.begin;
        if (next.completed_call) {
            ++paths;
            assign(frame,next.completed_call->result,std::move(next.call_result));
            point(fn,state,frame,*next.completed_call,true);
        }
        pending.pop_back();
    }
}

std::vector<Outcome> Engine::run_program(const Function& entry,State state,const std::vector<Value>& args) {
    state.running_program=true;
    auto starts=single_outcome({std::move(state),{}});
    for (auto id:program.startup_functions) {
        const auto* startup=program.find(id);
        if (!startup) fail(entry.span,"program initializer is unavailable");
        std::vector<Outcome> next;
        for (auto& start:starts) {
            if (start.terminated) {next.push_back(std::move(start));continue;}
            guard_native_stack(startup->span);
            auto outcomes=invoke(*startup,std::move(start.state()),{},0,startup->span);
            next.insert(next.end(),std::make_move_iterator(outcomes.begin()),std::make_move_iterator(outcomes.end()));
        }
        starts=std::move(next);
    }
    std::vector<Outcome> pending;
    for (auto& start:starts) {
        if (start.terminated) {pending.push_back(std::move(start));continue;}
        if (!program.startup_functions.empty() && entry.id!=test_entry &&
            call_stack.empty() && active_invocations.empty() && args.size()==2 && args[0].symbol &&
            args[1].address.kind==AddressKind::Region && !args[1].address.sum_member && !args[1].address.offset_symbol &&
            args[1].address.offset.exact() && args[1].address.offset.low==0) {
            // The original hosted-entry receipt identifies the actual
            // compiler-owned boundary, not a current memory permission.
            // Preserve even an invalidated argv region and every existing
            // exposure flag; actual native publication blocks collection.
            const auto argv=start.state().regions.find(args[1].address.region);
            if (argv!=start.state().regions.end() && argv->second.alive==Liveness::Live &&
                argv->second.native_entry_argv_count==args[0].symbol)
                project_closed_call(start,1,args,true);
        }
        guard_native_stack(entry.span);
        auto outcomes=invoke(entry,std::move(start.state()),args,0,entry.span);
        pending.insert(pending.end(),std::make_move_iterator(outcomes.begin()),std::make_move_iterator(outcomes.end()));
    }
    std::vector<Outcome> completed;
    while (!pending.empty()) {
        auto result=std::move(pending.back());pending.pop_back();
        const auto exit=result.exit_span.file?result.exit_span:entry.span;
        budget(exit);
        if (result.terminated && !result.state().normal_termination) {completed.push_back(std::move(result));continue;}
        // The native exit operation does not return to its caller, but it
        // does run the existing program cleanup sequence. Do not forgive
        // leaked backing storage just because the call was non-returning.
        result.terminated=false;
        if (result.state().has_children()) fail(exit,"normal program exit leaves an unjoined child thread");
        validate_mutex_exit(result.state(),exit);
        if (!result.state().global_cleanup.empty()) {
            const auto cleanup=result.state().global_cleanup.back();
            result.state().global_cleanup.pop_back();
            const auto* fn=program.find(cleanup.function);
            if (!fn) fail(cleanup.span,"program cleanup function is unavailable");
            auto outcomes=call(*fn,std::move(result.state()),{},0,cleanup.span);
            for (auto& outcome:outcomes) {
                if (!outcome.terminated) end_stack(outcome.state(),outcome.state().global_slots.at(cleanup.slot),cleanup.span);
                outcome.result=result.result;outcome.exit_span=exit;
                pending.push_back(std::move(outcome));
            }
            continue;
        }
        for (const auto& [id,region]:result.state().regions) {
            const bool borrowed_startup_prefix=region.native_entry_argv_count && region.kind==RegionKind::External && region.read_only &&
                region.typed_prefix && region.objects.empty() && region.object_regions.empty() && !region.class_tail && !region.native_opaque &&
                !region.placement_object && !region.declared_bytes && !region.backing && !region.parent;
            if (region.declared_bytes || (region.has_objects() && !borrowed_startup_prefix) || (region.placement_object && region.alive==Liveness::Live))
                undestroyed(exit,result.state(),id,"normal program boundary leaves a construction obligation outstanding");
            if (region.kind==RegionKind::Resource && region.alive==Liveness::Live)
                overwritten_resource(exit,result.state(),id,"normal program boundary leaves an owned resource unreleased");
        }
        completed.push_back(std::move(result));
    }
    return completed;
}

// Directory-provider ordinary functions are source implementations, not
// public native entries of this consuming artifact. Retain every other
// function as an independent root (including all user functions), every
// ordinary address-taken/virtual target, TLS accessor and actual startup/test root.
// A compiler-private ABI callback whose only address sites are themselves
// disconnected never escapes to a foreign caller, so is not a root by itself.
// Follow every explicit function reference, even on an infeasible branch.
// Only entirely disconnected provider bodies may be omitted; the driver
// must not emit their native definitions after successful verification.
std::set<usize> unreachable_provider_functions(const Program& program, const frontend::SourceFileTable& sources,
    const IdentifierTable& identifiers, Function::ID test_entry) {
    std::set<usize> disconnected_providers;
    std::set<usize> address_taken;
    for (const auto& fn : program.functions)
        for (const auto& block : fn.blocks) for (const auto& ins : block.instructions)
            if ((ins.kind==I::Kind::FunctionAddress || ins.kind==I::Kind::VirtualFunctionAddress) && ins.callee)
                address_taken.insert(ins.callee.index());
    const auto candidate = [&](const Function& fn) {
        if (fn.source_private_tls_accessor && fn.source_replayed_caller_requirements && fn.id &&
            !fn.blocks.empty() && !fn.external && !fn.native_extern && fn.function_abi.empty() &&
            std::any_of(program.thread_local_accessors.begin(),program.thread_local_accessors.end(),[&](const auto& entry) {
                return entry.second==fn.id;
            })) return true;
        if (fn.source_private_abi_callback && fn.source_replayed_caller_requirements && fn.id &&
            !fn.blocks.empty() && !fn.external && !fn.native_extern && !fn.exported &&
            !fn.function_abi.empty() && fn.native_symbol.empty()) return true;
        if ((fn.source_replayed_atomic_fence || fn.source_replayed_caller_requirements || fn.source_defer_candidate) &&
            fn.id && !fn.blocks.empty() && !fn.external &&
            !fn.native_extern && fn.function_abi.empty() && fn.native_symbol.empty())
            return true;
        if (!fn.id || fn.blocks.empty() || fn.external || fn.exported || fn.native_extern ||
            fn.inline_imported || fn.program_lifetime_helper || fn.anonymous_lambda ||
            identifiers.find(fn.name) == "main" || !sources.contains(fn.span.file))
            return false;
        if ((!fn.function_abi.empty() || !fn.native_symbol.empty()) &&
            !is_private_provider_abi_definition(program, identifiers, fn))
            return false;
        const auto& file = sources.get(fn.span.file);
        return !file.imported_library_source && sources.is_source_library(file.library_owner);
    };
    std::set<usize> retained;
    std::vector<Function::ID> pending_roots;
    for (const auto& fn : program.functions)
        if (fn.id && (!candidate(fn) || (address_taken.contains(fn.id.index()) &&
            !fn.source_private_abi_callback && !is_private_provider_abi_definition(program, identifiers, fn))))
            pending_roots.push_back(fn.id);
    for (auto id : program.startup_functions) pending_roots.push_back(id);
    for (const auto& [slot, id] : program.thread_local_accessors) {
        const auto* accessor=program.find(id);
        if (!accessor || !accessor->source_private_tls_accessor) pending_roots.push_back(id);
    }
    if (test_entry) pending_roots.push_back(test_entry);
    while (!pending_roots.empty()) {
        const auto id = pending_roots.back();
        pending_roots.pop_back();
        if (!id || !retained.insert(id.index()).second) continue;
        const auto* fn = program.find(id);
        if (!fn) continue; // the verifier diagnoses an actual unresolved call
        for (const auto& block : fn->blocks) for (const auto& ins : block.instructions)
            if (ins.callee) pending_roots.push_back(ins.callee);
    }
    for (const auto& fn : program.functions)
        if (candidate(fn) && !retained.contains(fn.id.index()))
            disconnected_providers.insert(fn.id.index());
    return disconnected_providers;
}

Verification Engine::run(const std::set<usize>& disconnected_providers,
    const ImmutableNativeStorage& immutable_storage, bool shared_library_target) {
    verified_native_storage=&immutable_storage;
    struct ResetNativeStorage { const ImmutableNativeStorage*& value; ~ResetNativeStorage(){value=nullptr;} } reset_native_storage{verified_native_storage};
    const auto native_stack=core::current_native_stack();
    native_stack_low=native_stack.low;native_stack_high=native_stack.high;
#ifdef _WIN32
    if (!native_stack_low || native_stack_high<=native_stack_low) {
        output.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,SourceSpan{},
            "native verifier stack allocation could not be established; no proof was established");
        output.report=R"({"status":"rejected","reason":"native stack allocation unavailable"})";
        return std::move(output);
    }
#endif
    ExecutionProfile execution_profile(native_stack,program.functions.size());
    profile=execution_profile.enabled?&execution_profile:nullptr;
    struct ResetProfile { ExecutionProfile*& value; ~ResetProfile(){value=nullptr;} } reset_profile{profile};
    // The omission list is evidence derived from the exact program, not a
    // caller-supplied permission to skip an arbitrary source definition.
    if (!disconnected_providers.empty() &&
        disconnected_providers != unreachable_provider_functions(program, sources, identifiers, test_entry)) {
        output.diagnostics.emplace_back(core::ErrorCode::StateProofFailed, SourceSpan{},
            "disconnected source-provider set does not match the retained reference closure");
        output.report = R"({"status":"rejected","reason":"invalid source-provider reachability evidence"})";
        return std::move(output);
    }
    try { register_primitives(); }
    catch (Failure& error) { output.diagnostics.push_back(std::move(error.error)); }
    if (!output.diagnostics.empty()) {
        output.report = R"({"status":"rejected","reason":"invalid trusted primitive contract"})";
        return std::move(output);
    }
    // Native readonly byte objects exist before any program initializer.
    // Install each actual backing once per independent proof state. Keep
    // exact byte facts for small payloads, and initialized extent (not
    // invented byte values) for large generated binaries.
    const auto seed_native_storage = [&](State& state) {
        for (const auto& [slot, bytes] : immutable_storage) {
            if (!bytes || bytes->empty() || slot >= program.globals.size() ||
                slot >= program.named_storage.size())
                fail({}, "invalid verified native immutable storage evidence");
            const auto& named = program.named_storage[slot];
            const auto type = program.globals[slot];
            const auto* cls = program.find(type.class_type);
            if (!named.external || named.native_symbol.empty() || type.pointer_depth || type.reference_access ||
                !cls || !cls->array_element.class_type || cls->array_count != bytes->size() ||
                builtin(cls->array_element) != K::kw_u08 || cls->array_element.pointer_depth)
                fail({}, "verified native byte object does not match its resolved declaration");
            if (state.global_slots.contains(slot)) fail({}, "duplicate verified native byte object identity");
            const auto id = state.fresh();
            Region region; region.kind=RegionKind::Literal; region.alive=Liveness::Live;
            region.nullness=Nullness::NonNull; region.object_type=type;
            region.extent=Interval::constant(static_cast<i64>(bytes->size()));
            region.alignment=1; region.read_only=true; region.initialized_all=true;
            const auto nul=bytes->find('\0');
            if (nul!=std::string::npos) region.literal_first_nul=static_cast<i64>(nul);
            if (bytes->size()<=64) for (usize index=0; index<bytes->size(); ++index) {
                Value unit; unit.type=cls->array_element;
                unit.range=Interval::constant(static_cast<u08>((*bytes)[index]));
                region.cells.emplace(static_cast<i64>(index), Cell{unit.type,state.remember(unit)});
            }
            state.regions.emplace(id,std::move(region));
            state.global_slots.emplace(slot,id);
        }
    };
    std::vector<Failure> pending;
    std::map<usize,std::vector<State::RequirementOrigin>> verified_requirements;
    std::set<usize> address_taken, global_dependent;
    auto diagnostic_dependent=test_diagnostics.reporters;
    // The static-library proof flag is available before the producer's
    // library identity is published to the native/CBI lowering.
    const bool library=static_contracts || shared_library_target || !program.library_name.empty();
    const bool executable=executable_target && !library && std::any_of(program.functions.begin(),program.functions.end(),
        [&](const auto& fn){return !fn.external && !fn.blocks.empty() && identifiers.find(fn.name)=="main";});
    for (const auto& function:program.functions) {
        if (function.program_lifetime_helper) global_dependent.insert(function.id.index());
        for (const auto& block:function.blocks) for (const auto& ins:block.instructions) {
            if ((ins.kind==I::Kind::FunctionAddress || ins.kind==I::Kind::VirtualFunctionAddress) && ins.callee)
                address_taken.insert(ins.callee.index());
            if (ins.kind==I::Kind::GlobalAddress || ins.kind==I::Kind::RegisterDestruction ||
                (ins.kind==I::Kind::IndirectCall && !program.globals.empty())) global_dependent.insert(function.id.index());
        }
    }
    // Callers of a global-dependent function also require the program's
    // actual initialization/mutation context, not a fictional initial value.
    bool changed=true;
    while (changed) {
        changed=false;
        for (const auto& function:program.functions) {
            if (global_dependent.contains(function.id.index())) continue;
            for (const auto& block:function.blocks) for (const auto& ins:block.instructions)
                if (ins.callee && global_dependent.contains(ins.callee.index()))
                    changed|=global_dependent.insert(function.id.index()).second;
        }
    }
    changed=true;
    while (changed) {
        changed=false;
        for (const auto& function:program.functions) {
            if (diagnostic_dependent.contains(function.id.index())) continue;
            for (const auto& block:function.blocks) for (const auto& ins:block.instructions)
                if (ins.callee && diagnostic_dependent.contains(ins.callee.index()))
                    changed|=diagnostic_dependent.insert(function.id.index()).second;
        }
    }
    // Function-pointer parameters do not identify their target by type alone.
    // In a closed executable, a private, non-address-taken Cinnabar function
    // can instead be checked in every concrete caller context. Do not waive
    // independent checking for orphan callback functions (or cycles) with no
    // path from a retained independent root. Native and exported entries
    // remain arbitrary-input roots, even if they also have concrete callers.
    const auto takes_callback = [&](const Function& fn) {
        return std::any_of(fn.parameters.begin(),fn.parameters.end(),[&](const auto& parameter) {
            const auto& type=parameter.type;
            const auto* cls=program.find(type.class_type);
            return type.pointer_depth==1 && !type.reference_access && cls && cls->function_signature;
        });
    };
    const auto existing_contextual = [&](const Function& fn) {
        if (takes_callback(fn)) return false;
        const bool test_contextual=test_entry && diagnostic_dependent.contains(fn.id.index()) &&
            !fn.native_extern && fn.function_abi.empty() && fn.native_symbol.empty() &&
            !fn.program_lifetime_helper && (executable || !fn.exported);
        // Directory-source provider methods are privatized by the consuming
        // library: their real calls, not arbitrary receiver roots, establish
        // context. Keep exports, native/address-taken entries and callback
        // parameters subject to the independent entry rules.
        const bool private_provider_method=library && !fn.exported && !fn.inline_imported &&
            !fn.program_lifetime_helper && !fn.anonymous_lambda && contextual(fn) &&
            sources.contains(fn.span.file) && !sources.get(fn.span.file).imported_library_source &&
            sources.is_source_library(sources.get(fn.span.file).library_owner);
        const bool private_tls_accessor=executable && !fn.external && !fn.exported && !fn.native_extern &&
            std::any_of(program.thread_local_accessors.begin(),program.thread_local_accessors.end(),[&](const auto& entry) {
                return entry.second==fn.id;
            });
        const bool private_mutex_helper=executable && !fn.external && !fn.exported && !fn.native_extern &&
            fn.function_abi.empty() && fn.native_symbol.empty() &&
            std::any_of(fn.blocks.begin(),fn.blocks.end(),[&](const auto& block) {
                return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                    const auto* operation=ins.kind==I::Kind::Call && ins.callee?program.find(ins.callee):nullptr;
                    return operation && operation->function_abi==core::intrinsic_binding &&
                        core::checked_proof_intrinsic(core::find_intrinsic(identifiers.find(operation->name)));
                });
            });
        // Concrete instances of source-replayed templates are implementation
        // details of this library, even when the template declaration is
        // exported. Rich CBI preserves their syntax, not native instantiation
        // symbols (frontend/library/build.cpp); consumers instantiate again.
        // Independently checking such a receiver invents object state that
        // is not the state established by any caller. Instead prove every
        // actual call from retained ordinary roots/startup/test roots.
        // Native/address-taken entries remain independent boundaries.
        const bool source_template_instance=library && !fn.external && !fn.inline_imported &&
            !fn.native_extern && fn.function_abi.empty() && fn.native_symbol.empty() &&
            !fn.program_lifetime_helper && !fn.anonymous_lambda &&
            fn.source_replayed_template;
        const bool local_contextual=fn.source_replayed_atomic_fence ||
            (fn.source_replayed_caller_requirements && !fn.source_private_abi_callback && !disconnected_providers.contains(fn.id.index())) ||
            private_tls_accessor || private_mutex_helper || source_template_instance ||
            ((executable || private_provider_method) && !fn.native_extern && fn.function_abi.empty() &&
            fn.native_symbol.empty() && (contextual(fn) ||
                                         (!fn.exported && global_dependent.contains(fn.id.index()))));
        return fn.id != test_entry && (test_contextual || local_contextual) &&
            !address_taken.contains(fn.id.index()) && identifiers.find(fn.name)!="main";
    };
    // A native callback has an independently callable ABI in libraries.
    // In a closed executable only, a nonexported callback whose every
    // address use is the verified spawn entry argument may instead receive
    // its actual context from that spawn. No arbitrary escaped address or
    // unrelated native entry receives this permission.
    std::map<usize,std::set<usize>> spawn_callback_sites;
    std::set<usize> escaped_spawn_callbacks;
    std::map<usize,std::set<usize>> registered_callback_sites;
    std::set<usize> escaped_registered_callbacks;
    const auto* registration_trace_filter=std::getenv("CRUCIBLE_PROOF_REGISTRATION_TRACE");
    const auto trace_registration_ir=[&](const Function& fn) {
        std::fprintf(stderr,"PROOF_REGISTRATION_TRACE function=%s id=%zu blocks=%zu exported=%d external=%d abstract=%d abi=%s native=%s private_abi=%d replay=%d\n",
            std::string(identifiers.find(fn.name)).c_str(),fn.id.index(),fn.blocks.size(),fn.exported,fn.external,fn.abstract_contract,
            fn.function_abi.c_str(),fn.native_symbol.c_str(),fn.source_private_abi_callback,fn.source_replayed_caller_requirements);
        for (const auto& block:fn.blocks) {
            for (const auto& ins:block.instructions) {
                const auto* callee=ins.callee?program.find(ins.callee):nullptr;
                std::fprintf(stderr,"PROOF_REGISTRATION_TRACE ir block=%zu kind=%u result=%zu field=%zu type=%zu/%u/%u operand=%zu/%u/%u flag=%d callee=%s",
                    block.id.index(),static_cast<unsigned>(ins.kind),ins.result?ins.result.index()+1:0,ins.field_index,
                    ins.type.class_type?ins.type.class_type.index()+1:0,ins.type.pointer_depth,static_cast<unsigned>(ins.type.reference_access),
                    ins.operand_type.class_type?ins.operand_type.class_type.index()+1:0,ins.operand_type.pointer_depth,static_cast<unsigned>(ins.operand_type.reference_access),
                    ins.boolean,callee?std::string(identifiers.find(callee->name)).c_str():"-");
                for (auto arg:ins.arguments) std::fprintf(stderr," arg=%zu",arg?arg.index()+1:0);
                std::fprintf(stderr,"\n");
            }
            const auto& term=block.terminator;
            std::fprintf(stderr,"PROOF_REGISTRATION_TRACE term block=%zu kind=%u value=%zu condition=%zu\n",block.id.index(),static_cast<unsigned>(term.kind),
                term.value?term.value.index()+1:0,term.condition?term.condition.index()+1:0);
        }
    };
    // Registration is an exact native capability, not a proof of arbitrary
    // dispatch. Only its modeled single native observation can consume a
    // local WNDCLASS record containing a private callback address.
    bool tracing_registration=false;
    const auto trace_reject=[&](const char* reason) {if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE rejected=%s\n",reason);return false;};
    const auto exact_registration=[&](const Function& fn) {
        if (tracing_registration) trace_registration_ir(fn);
        if (!fn.external || !fn.abstract_contract || fn.function_abi!= "\"system\"" ||
            fn.parameters.size()!=1 || fn.blocks.size()!=1) return trace_reject("native shape");
        usize requires_registration=0,observes_registration=0,native_calls=0;
        for (const auto& ins:fn.blocks.front().instructions) {
            if (ins.kind==I::Kind::IndirectCall || ins.kind==I::Kind::FunctionAddress ||
                ins.kind==I::Kind::VirtualFunctionAddress || ins.kind==I::Kind::GlobalAddress) return trace_reject("native address use");
            if (ins.kind!=I::Kind::Call) continue;
            if (ins.callee==fn.id) {++native_calls;continue;}
            const auto* op=program.find(ins.callee);
            if (!op || op->function_abi!=core::intrinsic_binding) return trace_reject("unexpected native helper");
            const auto intrinsic=core::find_intrinsic(identifiers.find(op->name));
            if (intrinsic==core::Intrinsic::AbstractRequireWindowClassRegistration) ++requires_registration;
            else if (intrinsic==core::Intrinsic::AbstractObserveWindowClassRegistration) ++observes_registration;
            else return trace_reject("unexpected native intrinsic");
        }
        if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE native counts require=%zu observe=%zu self=%zu\n",requires_registration,observes_registration,native_calls);
        return requires_registration==1 && observes_registration==1 && native_calls==1 &&
            fn.blocks.front().terminator.kind==Function::BasicBlock::Terminator::Kind::Return;
    };
    if (executable) for (const auto& owner:program.functions) {
        if (!owner.id || owner.external || owner.blocks.empty() || disconnected_providers.contains(owner.id.index())) continue;
        if (std::none_of(owner.blocks.begin(),owner.blocks.end(),[](const auto& block) {
            return std::any_of(block.instructions.begin(),block.instructions.end(),[](const auto& ins) {
                return ins.kind==I::Kind::FunctionAddress || ins.kind==I::Kind::VirtualFunctionAddress;
            });
        })) continue;
        struct Use { const I* consumer{}; usize argument{},count{}; };
        std::map<usize,Use> uses;
        std::map<usize,std::vector<Use>> instruction_uses;
        std::map<usize,const I*> definitions;
        std::set<usize> terminator_uses;
        const auto use=[&](intermediate::Value::ID value,const I* consumer=nullptr,usize argument=0) {
            if (!value) return;
            auto& found=uses[value.index()];found.consumer=consumer;found.argument=argument;++found.count;
        };
        for (const auto& block:owner.blocks) {
            for (const auto& instruction:block.instructions) {
                if (instruction.result) definitions[instruction.result.index()]=&instruction;
                for (usize index=0;index<instruction.arguments.size();++index) {
                    const auto value=instruction.arguments[index];
                    use(value,&instruction,index);
                    if (value) instruction_uses[value.index()].push_back(Use{&instruction,index,1});
                }
            }
            use(block.terminator.value);use(block.terminator.condition);
            if (block.terminator.value) terminator_uses.insert(block.terminator.value.index());
            if (block.terminator.condition) terminator_uses.insert(block.terminator.condition.index());
        }
        // Walk only identity-preserving pointer qualification conversions.
        // No integer cast, loaded pointer, aliasing address or aggregate copy
        // is admitted in the registration escape proof.
        const auto qualification=[](const I& ins) {
            return ins.kind==I::Kind::Conversion && ins.arguments.size()==1 &&
                ins.type.pointer_depth==1 && ins.operand_type.pointer_depth==1 &&
                ins.type.class_type==ins.operand_type.class_type;
        };
        const auto origin=[&](intermediate::Value::ID value) -> const I* {
            std::set<usize> seen;
            while (value && seen.insert(value.index()).second) {
                const auto found=definitions.find(value.index());
                if (found==definitions.end()) return nullptr;
                if (!qualification(*found->second)) return found->second;
                value=found->second->arguments.front();
            }
            return nullptr;
        };
        const auto local_registration=[&](const I& store) {
            if (store.kind!=I::Kind::Store || store.arguments.size()!=2) return trace_reject("callback is not stored");
            const auto* field=origin(store.arguments[0]);
            if (!field || field->kind!=I::Kind::FieldAddress || field->field_index!=1 || field->arguments.size()!=1) return trace_reject("callback store field origin");
            const auto* allocation=origin(field->arguments.front());
            if (!allocation || allocation->kind!=I::Kind::Allocate || allocation->boolean || !allocation->result ||
                allocation->operand_type!=field->operand_type) return trace_reject("record allocation origin/type");
            // Every use of the local record and each derived field address
            // is classified. A record may be initialized in-place, but may
            // neither be loaded/copied nor passed to any other operation.
            std::vector<std::pair<intermediate::Value::ID,bool>> pending_values{{allocation->result,false}};
            std::set<usize> seen;
            usize registrations=0;
            while (!pending_values.empty()) {
                const auto [value,is_field]=pending_values.back();pending_values.pop_back();
                if (!value || !seen.insert(value.index()).second || terminator_uses.contains(value.index())) return trace_reject("record or field terminator/repeated origin");
                if (const auto found=instruction_uses.find(value.index());found!=instruction_uses.end()) for (const auto& use:found->second) {
                    const auto& ins=*use.consumer;
                    if (use.argument!=0) return trace_reject("record or field nonzero argument escape");
                    if (qualification(ins)) {pending_values.emplace_back(ins.result,is_field);continue;}
                    if (ins.kind==I::Kind::Store && ins.arguments.size()==2) continue;
                    // Default class construction materializes a designation
                    // load even when the object remains solely in this local
                    // storage. The actual checked read is unchanged; only an
                    // exact whole-record SSA value with no instruction,
                    // terminator or lifetime consumer cannot publish the
                    // callback. Any consumed aggregate still rejects.
                    if (!is_field && ins.kind==I::Kind::Load && ins.arguments.size()==1 &&
                        ins.type==allocation->operand_type && ins.result && !uses.contains(ins.result.index())) continue;
                    if (!is_field && ins.kind==I::Kind::FieldAddress && ins.arguments.size()==1 &&
                        ins.operand_type==allocation->operand_type) {pending_values.emplace_back(ins.result,true);continue;}
                    if (!is_field && ins.kind==I::Kind::Call && ins.arguments.size()==1) {
                        if (const auto* callee=program.find(ins.callee);callee && exact_registration(*callee)) {++registrations;continue;}
                    }
                    if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE unexpected record use kind=%u field=%d id=%zu arg=%zu\n",static_cast<unsigned>(ins.kind),is_field,value.index()+1,use.argument);
                    return trace_reject("unclassified record or field instruction");
                }
            }
            // Lifetime instructions cannot publish the address. Any native
            // destruction registration is an ordinary instruction above and
            // is therefore rejected, as are all terminator uses.
            if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE registration calls=%zu\n",registrations);
            return registrations==1;
        };
        for (const auto& end:owner.lifetime_ends) {use(end.address);use(end.relocation_destination);}
        for (const auto& transition:owner.lifetime_transitions) {use(transition.address);use(transition.count);}
        for (const auto& block:owner.blocks) for (const auto& address:block.instructions) {
            if ((address.kind!=I::Kind::FunctionAddress && address.kind!=I::Kind::VirtualFunctionAddress) || !address.callee || !address.result) continue;
            const auto target=address.callee.index();
            const auto* target_fn=program.find(address.callee);
            tracing_registration=registration_trace_filter && *registration_trace_filter && target_fn &&
                (std::string_view(registration_trace_filter)=="*" || identifiers.find(target_fn->name).find(registration_trace_filter)!=std::string_view::npos);
            if (tracing_registration) {trace_registration_ir(*target_fn);trace_registration_ir(owner);}
            if (address.kind!=I::Kind::FunctionAddress) {escaped_spawn_callbacks.insert(target);escaped_registered_callbacks.insert(target);continue;}
            auto value=address.result;
            std::set<usize> seen;
            bool modeled=false,registered=false;
            while (value && seen.insert(value.index()).second) {
                const auto used=uses.find(value.index());
                if (used==uses.end() || used->second.count!=1 || !used->second.consumer) {
                    if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE callback use count=%zu id=%zu\n",used==uses.end()?0:used->second.count,value.index()+1);
                    break;
                }
                const auto* consumer=used->second.consumer;
                const auto argument=used->second.argument;
                if (consumer->kind==I::Kind::Conversion && consumer->type.pointer_depth==1 && consumer->operand_type.pointer_depth==1) {
                    value=consumer->result;continue;
                }
                if (consumer->kind==I::Kind::Store && argument==1) registered=local_registration(*consumer);
                if (consumer->kind==I::Kind::Call && consumer->callee) {
                    const auto found=primitives.find(consumer->callee.index());
                    modeled=found!=primitives.end() && found->second.kind==Primitive::Kind::Spawn &&
                        argument==found->second.source_parameter;
                    if (!modeled) if (const auto* wrapper=program.find(consumer->callee)) {
                        if (auto imported=program.imported_thread_contracts.find(wrapper->native_symbol);imported!=program.imported_thread_contracts.end())
                            modeled=imported->second.spawn && imported->second.callback_parameter==argument;
                        if (!modeled && wrapper->abstract_contract && argument<wrapper->parameters.size()) {
                            const auto type=wrapper->parameters[argument].type;
                            const bool unique=std::count_if(wrapper->parameters.begin(),wrapper->parameters.end(),[&](const auto& parameter) {
                                return parameter.type==type;
                            })==1;
                            if (unique) modeled=std::any_of(wrapper->blocks.begin(),wrapper->blocks.end(),[&](const auto& candidate) {
                                return std::any_of(candidate.instructions.begin(),candidate.instructions.end(),[&](const auto& ins) {
                                    if (ins.kind!=I::Kind::Call || !ins.callee) return false;
                                    const auto* operation=program.find(ins.callee);
                                    return operation && operation->function_abi==core::intrinsic_binding &&
                                        core::find_intrinsic(identifiers.find(operation->name))==core::Intrinsic::AbstractThreadSpawn &&
                                        operation->parameters.size()>=3 && operation->parameters[1].type==type;
                                });
                            });
                        }
                        const bool contains_spawn=std::any_of(wrapper->blocks.begin(),wrapper->blocks.end(),[&](const auto& candidate) {
                            return std::any_of(candidate.instructions.begin(),candidate.instructions.end(),[&](const auto& ins) {
                                if (ins.kind!=I::Kind::Call || !ins.callee) return false;
                                const auto op=primitives.find(ins.callee.index());
                                return op!=primitives.end() && op->second.kind==Primitive::Kind::Spawn;
                            });
                        });
                        if (contains_spawn) if (const auto* plan=linear_summary(*wrapper);plan && plan->thread_transition)
                            modeled=plan->spawn_callback_parameters.contains(argument);
                    }
                }
                break;
            }
            if (modeled) spawn_callback_sites[target].insert(owner.id.index());
            else escaped_spawn_callbacks.insert(target);
            if (tracing_registration) std::fprintf(stderr,"PROOF_REGISTRATION_TRACE address result registration=%d spawn=%d owner=%zu target=%zu\n",registered,modeled,owner.id.index(),target);
            if (registered) registered_callback_sites[target].insert(owner.id.index());
            else escaped_registered_callbacks.insert(target);
        }
    }
    const auto spawn_callback_candidate=[&](const Function& fn) {
        // A compiler-generated system lambda has its own internal ABI
        // entry, never a published native symbol. It can use the same
        // closed-executable spawn-only proof as an ordinary private
        // native callback, but arbitrary/escaping lambdas cannot.
        const bool generated_system_lambda=fn.anonymous_lambda &&
            fn.function_abi=="\"system\"" && fn.native_symbol.empty() &&
            identifiers.find(fn.name).starts_with("$lambda.system.");
        return executable && fn.id && fn.id!=test_entry && !fn.exported && !fn.external && !fn.native_extern &&
            !fn.function_abi.empty() && !fn.program_lifetime_helper && (!fn.anonymous_lambda || generated_system_lambda) &&
            spawn_callback_sites.contains(fn.id.index()) && !escaped_spawn_callbacks.contains(fn.id.index());
    };
    const auto registered_callback_candidate=[&](const Function& fn) {
        return executable && fn.id && fn.id!=test_entry && !fn.exported && !fn.external && !fn.native_extern &&
            fn.source_private_abi_callback && fn.function_abi=="\"system\"" && fn.native_symbol.empty() &&
            !fn.program_lifetime_helper && !fn.anonymous_lambda &&
            registered_callback_sites.contains(fn.id.index()) && !escaped_registered_callbacks.contains(fn.id.index());
    };
    const auto thread_transition_candidate=[&](const Function& fn) {
        if (!executable || !fn.id || fn.id==test_entry || fn.exported || fn.external ||
            fn.native_extern || !fn.function_abi.empty() || !fn.native_symbol.empty() ||
            fn.program_lifetime_helper || address_taken.contains(fn.id.index()) || identifiers.find(fn.name)=="main") return false;
        const bool direct_thread=std::any_of(fn.blocks.begin(),fn.blocks.end(),[&](const auto& block) {
            return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& ins) {
                if (ins.kind!=I::Kind::Call || !ins.callee) return false;
                const auto found=primitives.find(ins.callee.index());
                return found!=primitives.end() && (found->second.kind==Primitive::Kind::Spawn || found->second.kind==Primitive::Kind::Join);
            });
        });
        if (!direct_thread) return false;
        const auto* plan=linear_summary(fn);
        return plan && plan->thread_transition;
    };
    const auto callback_candidate = [&](const Function& fn) {
        if (!executable || !fn.id || fn.id==test_entry || fn.exported || fn.external ||
            fn.native_extern || !fn.function_abi.empty() || !fn.native_symbol.empty() ||
            fn.program_lifetime_helper || address_taken.contains(fn.id.index()) ||
            identifiers.find(fn.name)=="main") return false;
        return takes_callback(fn);
    };
    // A private recursive component can be instantiated in its actual
    // callers, just like a private callback body. Exported/native/address-
    // taken entries still require independent arbitrary-input proofs. Find
    // SCCs iteratively so a large source graph cannot exhaust the host stack.
    std::map<usize,std::vector<usize>> calls,callers;
    for (const auto& fn:program.functions) {
        if (!fn.id || fn.external || fn.abstract_contract || fn.blocks.empty()) continue;
        auto& edges=calls[fn.id.index()];
        for (const auto& block:fn.blocks) for (const auto& ins:block.instructions) {
            if (ins.kind!=I::Kind::Call || !ins.callee) continue;
            const auto* callee=program.find(ins.callee);
            if (!callee || callee->external || callee->blocks.empty()) continue;
            edges.push_back(callee->id.index());callers[callee->id.index()].push_back(fn.id.index());
        }
    }
    std::set<usize> visited;
    recursive_functions.clear();
    std::vector<usize> finish_order;
    for (const auto& [root,edges]:calls) {
        if (!visited.insert(root).second) continue;
        std::vector<std::pair<usize,usize>> exploration{{root,0}};
        while (!exploration.empty()) {
            auto& [id,next]=exploration.back();
            const auto& successors=calls.at(id);
            if (next==successors.size()) {finish_order.push_back(id);exploration.pop_back();continue;}
            const auto successor=successors[next++];
            if (visited.insert(successor).second) exploration.emplace_back(successor,0);
        }
    }
    visited.clear();
    for (auto at=finish_order.rbegin();at!=finish_order.rend();++at) {
        if (!visited.insert(*at).second) continue;
        std::vector<usize> component{*at},pending_component{*at};
        while (!pending_component.empty()) {
            const auto id=pending_component.back();pending_component.pop_back();
            if (auto incoming=callers.find(id);incoming!=callers.end()) for (auto predecessor:incoming->second)
                if (visited.insert(predecessor).second) {component.push_back(predecessor);pending_component.push_back(predecessor);}
        }
        const auto& root_edges=calls.at(*at);
        if (component.size()>1 || std::find(root_edges.begin(),root_edges.end(),*at)!=root_edges.end())
            recursive_functions.insert(component.begin(),component.end());
    }
    const auto recursive_candidate=[&](const Function& fn) {
        return fn.id && recursive_functions.contains(fn.id.index()) && fn.id!=test_entry && !fn.exported &&
            !fn.native_extern && fn.function_abi.empty() && fn.native_symbol.empty() && !fn.program_lifetime_helper &&
            !address_taken.contains(fn.id.index()) && identifiers.find(fn.name)!="main";
    };
    std::set<usize> direct_reachable, contextual_callbacks,contextual_recursive,contextual_thread_transitions;
    std::vector<Function::ID> direct_pending;
    for (const auto& fn:program.functions) {
        if (!fn.id || fn.external || fn.abstract_contract || fn.blocks.empty() || disconnected_providers.contains(fn.id.index())) continue;
        if (!existing_contextual(fn) && !callback_candidate(fn) && !recursive_candidate(fn) && !spawn_callback_candidate(fn) && !registered_callback_candidate(fn) && !thread_transition_candidate(fn)) direct_pending.push_back(fn.id);
    }
    direct_pending.insert(direct_pending.end(),program.startup_functions.begin(),program.startup_functions.end());
    while (!direct_pending.empty()) {
        const auto id=direct_pending.back(); direct_pending.pop_back();
        if (!direct_reachable.insert(id.index()).second) continue;
        const auto* fn=program.find(id);
        if (!fn || fn->external || fn->blocks.empty()) continue;
        if (callback_candidate(*fn)) contextual_callbacks.insert(id.index());
        if (thread_transition_candidate(*fn)) contextual_thread_transitions.insert(id.index());
        if (recursive_candidate(*fn)) contextual_recursive.insert(id.index());
        for (const auto& block:fn->blocks) for (const auto& ins:block.instructions)
            if ((ins.kind==I::Kind::Call || ins.kind==I::Kind::RegisterDestruction) && ins.callee)
                direct_pending.push_back(ins.callee);
    }
    std::set<usize> contextual_spawn_callbacks;
    for (const auto& fn:program.functions) if (spawn_callback_candidate(fn)) {
        const auto& sites=spawn_callback_sites.at(fn.id.index());
        if (!sites.empty() && std::all_of(sites.begin(),sites.end(),[&](usize owner){return direct_reachable.contains(owner);}))
            contextual_spawn_callbacks.insert(fn.id.index());
    }
    std::set<usize> contextual_registered_callbacks;
    for (const auto& fn:program.functions) {
        const bool candidate=registered_callback_candidate(fn);
        if (fn.id && fn.name && registration_trace_filter && *registration_trace_filter &&
            (std::string_view(registration_trace_filter)=="*" || identifiers.find(fn.name).find(registration_trace_filter)!=std::string_view::npos)) {
            std::fprintf(stderr,"PROOF_REGISTRATION_TRACE root name=%s id=%zu eligible=%d private_abi=%d sites=%d escaped=%d disconnected=%d\n",
                std::string(identifiers.find(fn.name)).c_str(),fn.id.index(),candidate,fn.source_private_abi_callback,
                registered_callback_sites.contains(fn.id.index()),escaped_registered_callbacks.contains(fn.id.index()),disconnected_providers.contains(fn.id.index()));
            if (const auto sites=registered_callback_sites.find(fn.id.index());sites!=registered_callback_sites.end()) for (auto owner:sites->second)
                std::fprintf(stderr,"PROOF_REGISTRATION_TRACE direct owner=%zu reachable=%d\n",owner,direct_reachable.contains(owner));
        }
        if (!candidate) continue;
        const auto& sites=registered_callback_sites.at(fn.id.index());
        if (!sites.empty() && std::all_of(sites.begin(),sites.end(),[&](usize owner){return direct_reachable.contains(owner);}))
            contextual_registered_callbacks.insert(fn.id.index());
    }
    // A library's startup is an actual once-only transition, not an
    // independently callable function with unknown initial storage. Prove it
    // in native initialization order, then retain only immutable, pointer-free
    // initialized values for arbitrary later entry points, plus scalar
    // lifetimes whose unrestricted value domain is an inductive invariant.
    // Replaying startup before each call would silently erase mutations.
    std::optional<State> library_globals;
    std::set<usize> mutable_scalar_slots, mutable_scalar_dependent;
    if (library && !program.startup_functions.empty()) {
        steps=0; paths=0; record_points=true;
        projection_exposed_regions.clear();projection_mutable_exposures.clear();projection_ambiguous_observer=false;
        ExecutionProfile::Root profile_root(profile,0,"library_startup",steps,paths);
        State initial; initial.running_program=true; initial.infer_requirements=false;
        std::set<usize> immutable;
        SourceSpan startup_span{};
        try {
            seed_native_storage(initial);
            auto starts=single_outcome({std::move(initial),{}});
            for (auto id:program.startup_functions) {
                const auto* startup=program.find(id);
                if (!startup) fail(startup_span,"library initializer is unavailable");
                startup_span=startup->span;
                for (const auto& block:startup->blocks) for (const auto& ins:block.instructions) {
                    if (!startup_span.file && ins.span.file) startup_span=ins.span;
                    if (ins.kind==I::Kind::GlobalAddress && ins.boolean && ins.operation==K::kw_const)
                        immutable.insert(ins.field_index);
                }
                std::vector<Outcome> next;
                for (auto& start:starts) {
                    if (start.terminated) { next.push_back(std::move(start)); continue; }
                    guard_native_stack(startup->span);
                    auto outcomes=invoke(*startup,std::move(start.state()),{},0,startup->span);
                    next.insert(next.end(),std::make_move_iterator(outcomes.begin()),std::make_move_iterator(outcomes.end()));
                }
                starts=std::move(next);
            }
            usize live_paths=0;
            for (const auto& start:starts) {
                if (start.terminated) continue;
                ++live_paths;
                if (start.state().has_children()) fail(startup_span,"library initialization leaves an unjoined child thread");
                // Cleanup of mutable globals after arbitrary independent
                // calls is not justified by the initializer snapshot.
                if (!start.state().global_cleanup.empty())
                    fail(start.state().global_cleanup.back().span,
                        "library global destruction requires a verified inter-call lifetime contract");
                for (const auto& [symbol,resource]:start.state().native_scalar_resources) if (resource.live)
                    fail(startup_span,"library initialization leaves an unsupported owned global native scalar resource");
                for (const auto& [id,region]:start.state().regions) {
                    if (region.declared_bytes || region.has_objects())
                        undestroyed(startup_span,start.state(),id,"library initialization leaves an unsupported constructed storage obligation");
                    if (region.kind==RegionKind::Resource && region.alive==Liveness::Live)
                        fail(startup_span,"library initialization leaves an unsupported owned global resource");
                }
            }
            // Keep a single deterministic startup snapshot for now. Multiple
            // successful initialization paths are checked above, but need a
            // correlated alternative contract before their values can be
            // made available across independent calls.
            if (live_paths==1) {
                auto source=std::find_if(starts.begin(),starts.end(),[](const auto& item){return !item.terminated;});
                State snapshot=std::move(source->state());
                std::set<Id> retained;
                const auto freeze=[&](auto&& self,Id id,std::set<Id>& graph)->bool {
                    const auto& region=snapshot.regions.at(id);
                    if (region.kind!=RegionKind::Global || region.alive!=Liveness::Live ||
                        region.object_type.pointer_depth || region.object_type.reference_access || !graph.insert(id).second)
                        return false;
                    if (scalar(region.object_type)) {
                        const auto cell=region.cells.find(0);
                        return cell!=region.cells.end() && same_object_type(cell->second.type,region.object_type) &&
                            !cell->second.value.type.pointer_depth && !cell->second.value.type.reference_access &&
                            cell->second.value.address.kind==AddressKind::Unknown;
                    }
                    if (!record(region.object_type)) return false;
                    const auto* cls=program.find(region.object_type.class_type);
                    if (!cls || region.fields.size()!=cls->fields.size()) return false;
                    for (usize index=0;index<cls->fields.size();++index) {
                        auto field=region.fields.find(index);
                        if (field==region.fields.end() || !self(self,field->second,graph)) return false;
                    }
                    return true;
                };
                for (auto at=snapshot.global_slots.begin();at!=snapshot.global_slots.end();) {
                    std::set<Id> graph;
                    if (immutable.contains(at->first) && freeze(freeze,at->second,graph)) {
                        retained.insert(graph.begin(),graph.end()); ++at;
                    } else if (at->first < program.named_storage.size() &&
                        !program.thread_local_slots.contains(at->first) &&
                        !immutable.contains(at->first) && freeze(freeze,at->second,graph) &&
                        graph.size()==1 && scalar_contract_domain(builtin(snapshot.regions.at(at->second).object_type))) {
                        // Startup establishes the live, initialized scalar
                        // lifetime, not its value on later entries. Widen to
                        // every value of its type and use a fresh symbol.
                        // Each independently checked transition must preserve
                        // this same invariant. No startup relation is assumed.
                        auto& region=snapshot.regions.at(at->second);
                        Value value; value.type=region.object_type; value.range=numeric_type_range(value.type);
                        region.cells.at(0).value=snapshot.remember(value);
                        region.read_only=false;
                        mutable_scalar_slots.insert(at->first);
                        retained.insert(at->second); ++at;
                    } else at=snapshot.global_slots.erase(at);
                }
                for (auto at=snapshot.regions.begin();at!=snapshot.regions.end();) {
                    if (retained.contains(at->first)) {
                        const bool mutable_scalar=std::any_of(mutable_scalar_slots.begin(),mutable_scalar_slots.end(),
                            [&](usize slot){return snapshot.global_slots.at(slot)==at->first;});
                        at->second.read_only=!mutable_scalar; ++at;
                    }
                    else at=snapshot.regions.erase(at);
                }
                snapshot.assumptions.clear(); snapshot.requirements.clear();
                snapshot.requirement_origins.clear(); snapshot.effects.clear();
                snapshot.inferred_byte_effects.clear(); snapshot.parameter_symbols.clear(); snapshot.parameter_member_symbols.clear();
                snapshot.pending_relinquish.clear();
                snapshot.independent_library_globals=true;
                library_globals=std::move(snapshot);
            }
            for (auto id:program.startup_functions) if (const auto* startup=program.find(id))
                summaries.push_back({{"function",identifiers.find(startup->name)},{"id",id.index()+1},
                    {"location",location(startup->span)},{"status","checked_library_initialization"},
                    {"normalPaths",live_paths}});
            profile_root.status="proved";
        } catch (Failure& error) {
            profile_root.status="unproved";
            pending.push_back(std::move(error));
        }
    }
    // Find mutable scalar users transitively, independently of immutable
    // startup users. Do not contaminate an unrelated immutable entry with a
    // mutable-global interference obligation.
    for (const auto& fn:program.functions) for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
        if ((ins.kind==I::Kind::GlobalAddress && mutable_scalar_slots.contains(ins.field_index)) ||
            (ins.kind==I::Kind::IndirectCall && !mutable_scalar_slots.empty()))
            mutable_scalar_dependent.insert(fn.id.index());
    changed=true;
    while (changed) {
        changed=false;
        for (const auto& fn:program.functions) if (!mutable_scalar_dependent.contains(fn.id.index()))
            for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
                if (ins.callee && mutable_scalar_dependent.contains(ins.callee.index()))
                    changed|=mutable_scalar_dependent.insert(fn.id.index()).second;
    }
    std::set<usize> native_resource_dependent;
    for (const auto& fn:program.functions) for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
        if (ins.callee) if (const auto* target=program.find(ins.callee);target && target->function_abi==core::intrinsic_binding &&
            core::find_intrinsic(identifiers.find(target->name))==core::Intrinsic::AbstractRequireScalarResource)
            native_resource_dependent.insert(fn.id.index());
    changed=true;
    while (changed) {
        changed=false;
        for (const auto& fn:program.functions) if (!native_resource_dependent.contains(fn.id.index()))
            for (const auto& block:fn.blocks) for (const auto& ins:block.instructions)
                if (ins.callee && native_resource_dependent.contains(ins.callee.index()))
                    changed|=native_resource_dependent.insert(fn.id.index()).second;
    }
    usize deferred_source_caller_obligations=0;
    for (const auto& fn : program.functions) {
        if (!fn.id || fn.external || fn.abstract_contract || fn.blocks.empty()) continue;
        // The helper's transition was checked in its actual startup context.
        // Registered cleanup is rejected until independent mutation and
        // destruction contracts can compose across a library boundary.
        if (library && fn.program_lifetime_helper) continue;
        if (stop.stop_requested()) { output.cancelled=true; break; }
        steps=0; paths=0; record_points=true;
        projection_exposed_regions.clear();projection_mutable_exposures.clear();projection_ambiguous_observer=false;
        Json entry{{"function",identifiers.find(fn.name)},{"id",fn.id.index()+1},{"location",location(fn.span)}};
        std::set<std::string> dependencies;
        for (const auto& block : fn.blocks) for (const auto& ins : block.instructions)
            if (ins.callee) if (const auto* callee=program.find(ins.callee))
                dependencies.insert(std::string(identifiers.find(callee->name)));
        entry["dependencies"]=dependencies;
        // An optional independent inference is not an execution root.
        // The exact native graph separately checks every actual reachable
        // call. Even a source body retained as an internal callee need not
        // establish an independent public native contract.
        const bool source_caller_probe=fn.source_defer_candidate && !address_taken.contains(fn.id.index());
        const bool publish_standalone_contracts=!source_caller_probe || fn.source_standalone_contracts_allowed;
        const bool closed_entry=fn.id==test_entry || fn.native_extern || !fn.native_symbol.empty() ||
            !fn.function_abi.empty() || address_taken.contains(fn.id.index()) || fn.program_lifetime_helper ||
            identifiers.find(fn.name)=="main";
        if (disconnected_providers.contains(fn.id.index()) && !source_caller_probe) {
            entry["status"]="deferred_unreachable_provider";
            entry["reason"]="outside all retained native, address-taken, setup, and test reference closures; native body omitted";
            summaries.push_back(std::move(entry));
            continue;
        }
        // A private class receiver has no arbitrary initialized layout to
        // assume. In an executable, instantiate its real transition graph
        // at every interpreted call instead. Exported/native/library entry
        // points still need an independent proof and cannot use this rule.
        // The compiler-owned reporter requires a live test step. On an
        // executable's Cinnabar call graph, even a source-level exported
        // declaration can be instantiated in its actual calling context.
        // Foreign/native entry points or exported library boundaries never
        // acquire this permission by annotation or contextual skipping.
        if (!source_caller_probe && (existing_contextual(fn) || contextual_callbacks.contains(fn.id.index()) ||
            contextual_recursive.contains(fn.id.index()) || contextual_spawn_callbacks.contains(fn.id.index()) ||
            contextual_registered_callbacks.contains(fn.id.index()) ||
            contextual_thread_transitions.contains(fn.id.index()))) {
            entry["status"]="requires_execution_context";
            summaries.push_back(std::move(entry));
            continue;
        }
        // A diagnostic-only probe of a source-only disconnected body is
        // not an actual retained code execution. Keep its call observations
        // separate from the reachability evidence checked before emission.
        struct SourceProbeCalls {
            std::set<usize>& calls;
            std::set<usize> saved;
            bool active;
            SourceProbeCalls(std::set<usize>& calls,bool probe):calls(calls),active(probe) {
                if (active) saved.swap(calls);
            }
            ~SourceProbeCalls() {if (active) calls.swap(saved);}
        } source_probe_calls{contextual_calls,source_caller_probe};
        struct OptionalSourceInference {
            bool& flag;
            bool previous;
            OptionalSourceInference(bool& target,bool active):flag(target),previous(target){flag=active;}
            ~OptionalSourceInference(){flag=previous;}
        } optional_source_probe{optional_source_inference,source_caller_probe};
        ExecutionProfile::Root profile_root(profile,fn.id.index()+1,identifiers.find(fn.name),steps,paths);
        try {
            if (!closed_entry && publish_standalone_contracts && !fn.source_replayed_caller_requirements &&
                !address_taken.contains(fn.id.index()) && !global_dependent.contains(fn.id.index()))
                if (auto contract=infer_thread_contract(fn)) {
                    output.thread_contracts.emplace(fn.id.index(),std::move(*contract));
                    entry["status"]="verified_parameterized_thread_transition";
                    entry["interfaceState"]="requires exact producer evidence and caller-dischargeable thread graph/handle obligations";
                    profile_root.status="proved_parameterized";
                    if (source_caller_probe) output.verified_source_roots.insert(fn.id.index());
                    summaries.push_back(std::move(entry));
                    continue;
                }
            State state;
            const bool mutable_scalar_entry=fn.id != test_entry && library && mutable_scalar_dependent.contains(fn.id.index());
            if (mutable_scalar_entry && (fn.native_extern || !fn.native_symbol.empty() || !fn.function_abi.empty() ||
                address_taken.contains(fn.id.index())))
                fail(fn.span,"native or address-taken mutable global entry needs a verified external interference contract");
            if (mutable_scalar_entry && std::any_of(fn.parameters.begin(),fn.parameters.end(),[&](const auto& parameter) {
                    return parameter.type.pointer_depth || parameter.type.reference_access || !scalar(parameter.type);
                }))
                fail(fn.span,"independent mutable global entry requires value parameters without external aliases");
            if (fn.id != test_entry && library && global_dependent.contains(fn.id.index())) {
                if (library_globals) state=*library_globals;
                if (!mutable_scalar_entry) for (auto slot:mutable_scalar_slots) {
                    if (auto at=state.global_slots.find(slot);at!=state.global_slots.end()) {
                        state.regions.erase(at->second); state.global_slots.erase(at);
                    }
                }
                state.running_program=true;
                state.independent_library_globals=true;
            }
            seed_native_storage(state);
            std::vector<Value> arguments;
            for (usize i=0;i<fn.parameters.size();++i) {
                arguments.push_back(symbolic_parameter(state,fn.parameters[i],i));
                if (i==0 && fn.readonly_receiver && identifiers.find(fn.parameters[i].name)=="this" &&
                    arguments.back().address.kind==AddressKind::Region)
                    state.regions.at(arguments.back().address.region).read_only=true;
            }
            // Only the actual native executable root has the CRT startup
            // contract. A source helper named main in a library or a
            // function with a similar parameter signature remains an
            // ordinary caller-checked function. The driver validates this
            // same exact global native-entry signature before emission.
            const auto startup_type=[&](Type type,K kind,usize depth) {
                const auto* cls=program.find(type.class_type);
                return cls && !cls->declaration.index && cls->builtin_type==kind && type.pointer_depth==depth &&
                    !type.reference_access && !type.mutable_pointers;
            };
            if (executable && identifiers.find(fn.name)=="main" && !fn.external && !fn.dynamic_import && fn.id!=test_entry &&
                (fn.native_symbol.empty() || fn.native_symbol=="main") && (fn.function_abi.empty() || fn.function_abi=="\"C\"") &&
                fn.span.file && !sources.get(fn.span.file).imported_library_source && arguments.size()==2 &&
                startup_type(fn.return_type,K::kw_i32,0) && startup_type(fn.parameters[0].type,K::kw_i32,0) &&
                startup_type(fn.parameters[1].type,K::kw_char,2) &&
                std::count_if(program.functions.begin(),program.functions.end(),[&](const auto& candidate) {
                    return candidate.id && !candidate.external && identifiers.find(candidate.name)=="main" &&
                        candidate.span.file && !sources.get(candidate.span.file).imported_library_source;
                })==1) {
                const auto stride=static_cast<i64>(program.target_layout.pointer_size);
                if (stride==4 || stride==8) {
                    // argc may be zero. The actual runtime guarantees argc
                    // initialized string pointers plus one null sentinel.
                    // Their entire native representation must fit size_t.
                    const i64 max_argc=stride==4?static_cast<i64>(0xffffffffULL/4-1):std::numeric_limits<i32>::max();
                    const auto count=arguments[0].symbol;
                    state.set_interval(count,{0,max_argc});
                    auto& region=state.regions.at(arguments[1].address.region);
                    region.kind=RegionKind::External;region.parameter.reset();region.parameter_path.clear();
                    region.alive=Liveness::Live;region.nullness=Nullness::NonNull;region.read_only=true;region.readable=true;
                    region.extent={stride,(max_argc+1)*stride};region.alignment=stride;region.requires_explicit_backing=true;
                    region.native_entry_argv_count=count;
                    auto element=fn.parameters[1].type;--element.pointer_depth;
                    region.object_type=element;
                    AffineBound slots;slots.constant=1;slots.terms.emplace(count,1);
                    region.typed_prefix=Region::TypedPrefix{element,slots,slots,state.fresh()};
                    state.effects.push_back("establish actual native executable argc/argv borrowed input contract");
                }
            }
            // An unannotated externally callable root cannot silently acquire
            // a new precondition. Native consumers cannot be checked here.
            // The initializer proof is local to this library. Imported
            // CBI operations must not silently acquire a global dependency.
            const bool independent_global=fn.id != test_entry && library && global_dependent.contains(fn.id.index());
            const bool inferred_byte=!closed_entry && !independent_global && !diagnostic_dependent.contains(fn.id.index()) && byte_wrapper(fn);
            // Ordinary Cinnabar static-library record entry points may infer
            // requirements from their bodies just like source-local functions.
            // Proof-enabled consumers must then discharge an exported state
            // summary; until that summary exists, an imported call is rejected.
            // Native ABI and address-taken boundaries remain closed roots.
            const bool has_pointer_input=std::any_of(fn.parameters.begin(),fn.parameters.end(),[](const auto& parameter) {
                return parameter.type.pointer_depth || parameter.type.reference_access;
            });
            const bool inferred_record=!closed_entry && static_contracts && (contextual(fn) || has_pointer_input) && fn.exported &&
                !fn.native_extern && fn.function_abi.empty() && !address_taken.contains(fn.id.index()) &&
                !fn.program_lifetime_helper;
            const bool inferred_native_resource=!closed_entry && static_contracts && native_resource_dependent.contains(fn.id.index()) &&
                fn.exported && !fn.native_extern && fn.function_abi.empty() && !address_taken.contains(fn.id.index()) && !fn.program_lifetime_helper;
            // The input-domain fallback is only for source-local inference,
            // not an arbitrary native or escaped-address entry. A verified
            // spawn/contextual callback has already taken its actual path
            // above and is not independently checked here.
            state.infer_requirements = !closed_entry && (inferred_byte || inferred_record || inferred_native_resource ||
                !(fn.exported || fn.native_extern || identifiers.find(fn.name) == "main" ||
                    fn.program_lifetime_helper || is_private_provider_abi_definition(program, identifiers, fn)));
            if (mutable_scalar_entry) {
                state.infer_requirements=false;
                entry["interfaceState"]="sequential initialized scalar global transition; exclusive calling context required; no callable CBI state summary published";
                entry["globalTransition"]={{"requiresExclusiveExecution",true},{"publishedToCBI",false},{"entryInvariant",Json::array()}};
                for (auto slot:mutable_scalar_slots) {
                    const auto& region=state.regions.at(state.global_slots.at(slot));
                    entry["globalTransition"]["entryInvariant"].push_back({{"storage",identifiers.find(program.named_storage[slot].name)},
                        {"lifetime","live"},{"value",value_fact(state,region.cells.at(0).value)}});
                }
            }
            if (inferred_record && !mutable_scalar_entry) entry["interfaceState"]="requires verified caller state; no record summary published";
            if (inferred_native_resource && !mutable_scalar_entry) entry["interfaceState"]="requires verified caller resource ownership; no native scalar resource summary published";
            state.infer_independent_object_end=state.infer_requirements && !state.running_program &&
                !state.independent_library_globals && !state.has_children() && !state.child_first_id &&
                !fn.native_extern && fn.function_abi.empty() && !fn.program_lifetime_helper &&
                !address_taken.contains(fn.id.index());
            // This is a new independent proof entry, not a nested call.
            // Checked library startup precedes these fresh incoming
            // parameters. No representative from an earlier proof may
            // enter with them. Subsequent writes still disable inference.
            if (state.infer_requirements && !state.has_children() && !state.child_first_id &&
                std::none_of(state.regions.begin(),state.regions.end(),[](const auto& region) {
                    return region.second.quantified_read_origin;
                })) state.quantified_read_ok=true;
            guard_native_stack(fn.span);
            auto results=fn.id == test_entry || (executable && identifiers.find(fn.name)=="main")
                ? run_program(fn,std::move(state),arguments) : invoke(fn,std::move(state),arguments,0,fn.span);
            if (independent_global) for (const auto& result:results) {
                if (result.terminated) continue;
                if (mutable_scalar_entry) {
                    if (result.state().has_children()) fail(fn.span,"mutable global transition leaves an unjoined child thread");
                    for (auto slot:mutable_scalar_slots) {
                        const auto found=result.state().global_slots.find(slot);
                        if (found==result.state().global_slots.end()) fail(fn.span,"mutable global transition loses storage identity");
                        const auto& region=result.state().regions.at(found->second);
                        const auto cell=region.cells.find(0);
                        if (region.alive!=Liveness::Live || region.kind!=RegionKind::Global ||
                            region.placement_object || region.storage_ended || region.occupant || region.declared_bytes ||
                            region.has_objects() || cell==region.cells.end() ||
                            !same_object_type(cell->second.type,region.object_type) ||
                            !same_object_type(cell->second.value.type,region.object_type) ||
                            cell->second.value.address.kind!=AddressKind::Unknown)
                            fail(fn.span,"mutable global transition must preserve its initialized scalar lifetime");
                    }
                }
                const auto escapes_global=[&](auto&& self,const Value& value)->bool {
                    if (value.address.kind==AddressKind::Region) {
                        auto at=result.state().regions.find(value.address.region);
                        if (at!=result.state().regions.end() && at->second.kind==RegionKind::Global) return true;
                    }
                    if (value.payload && self(self,*value.payload)) return true;
                    if (value.record_elements) for (const auto& [index,member]:*value.record_elements)
                        if (self(self,member)) return true;
                    if (value.array_elements) for (const auto& [offset,element]:*value.array_elements)
                        if (self(self,element)) return true;
                    return false;
                };
                if (escapes_global(escapes_global,result.result))
                    fail(result.exit_span.file?result.exit_span:fn.span,
                        "independent library entry cannot export a global address without a global-state contract");
                for (const auto& [id,region]:result.state().regions) {
                    if (region.alive!=Liveness::Live || region.kind==RegionKind::Global) continue;
                    const auto check=[&](const auto& cells) {
                        for (const auto& [offset,cell]:cells) if (escapes_global(escapes_global,cell.value))
                            fail(result.exit_span.file?result.exit_span:fn.span,
                                "independent library entry cannot let global storage escape without a global-state contract");
                    };
                    check(region.cells); check(region.symbolic_cells);
                }
            }
            const bool native_window_class_effect=std::any_of(results.begin(),results.end(),[](const auto& result) {
                return result.state().native_window_class_effect;
            });
            const bool inferred_object_end=std::any_of(results.begin(),results.end(),[](const auto& result) {
                return !result.state().inferred_independent_object_ends.empty();
            });
            if (inferred_object_end || fn.source_replayed_caller_requirements)
                entry["interfaceState"]="conditional complete-object lifetime requirements; exact source replay required, no callable CBI lifetime summary published";
            if (inferred_byte && !fn.source_replayed_caller_requirements) {
                if (native_window_class_effect) fail(fn.span,"byte CBI cannot publish native window callback registration effects");
                if (inferred_object_end) fail(fn.span,"byte CBI cannot publish an independent object lifetime requirement");
                auto contract=infer_byte_contract(fn,arguments,results);
                if (!contract) fail(fn.span,"cannot export a complete inferred byte-operation contract for this function");
                output.byte_contracts.emplace(fn.id.index(),std::move(*contract));
            }
            if (publish_standalone_contracts && !fn.source_replayed_caller_requirements && !native_window_class_effect && !inferred_object_end && !independent_global && !diagnostic_dependent.contains(fn.id.index()))
                if (auto contract=infer_scalar_contract(fn,arguments,results)) output.scalar_contracts.emplace(fn.id.index(),std::move(*contract));
            if (publish_standalone_contracts && !fn.source_replayed_caller_requirements && !native_window_class_effect && !inferred_object_end && static_contracts && !independent_global && !inferred_byte && !address_taken.contains(fn.id.index()) && !diagnostic_dependent.contains(fn.id.index()))
                if (auto contract=infer_record_contract(fn)) {
                    output.record_contracts.emplace(fn.id.index(),std::move(*contract));
                    entry["interfaceState"]="ordered record transition inferred; requires standalone static CBI";
                }
            // Unlike primitive-only forwarding, the abstract native wait
            // model must first establish its own independent proof above.
            // Publish only a single exact forwarding operation; consumers
            // replay the same checked native source on their actual state.
            if (publish_standalone_contracts && !fn.source_replayed_caller_requirements && !native_window_class_effect && !inferred_object_end && !independent_global && !inferred_byte && !address_taken.contains(fn.id.index()) &&
                !diagnostic_dependent.contains(fn.id.index()))
                if (auto contract=infer_thread_contract(fn,true)) {
                    output.thread_contracts.emplace(fn.id.index(),std::move(*contract));
                    entry["interfaceState"]="ordered native wait forwarding; caller capability checked by source replay";
                }
            entry["paths"]=Json::array();
            for (const auto& result : results) {
                auto& origins=verified_requirements[fn.id.index()];
                origins.insert(origins.end(),result.state().requirement_origins.begin(),result.state().requirement_origins.end());
                entry["paths"].push_back({{"conditions",result.state().assumptions},{"requires",result.state().requirements},
                    {"effects",result.state().effects},{"return",result.terminated?"termination":describe(result.state(),result.result)},
                    {"returnFact",result.terminated?Json(nullptr):value_fact(result.state(),result.result)}});
                if (!result.state().inferred_independent_object_ends.empty()) {
                    auto& obligations=entry["paths"].back()["independentObjectEnds"]=Json::array();
                    for (const auto& [object,requirement]:result.state().inferred_independent_object_ends) {
                        const auto* cls=program.find(requirement.type.class_type);
                        const auto& backing=result.state().regions.at(requirement.raw_backing);
                        obligations.push_back({{"parameter",requirement.parameter+1},{"path",requirement.parameter_path},
                            {"type",cls?identifiers.find(cls->name):std::string_view{}},
                            {"requires","independent complete placement at backing base, exclusive destruction responsibility, occupied scalar members"},
                            {"origin",location(requirement.origin)},{"completed",requirement.completed},
                            {"backingReleased",backing.alive==Liveness::Dead}});
                    }
                }
                if (mutable_scalar_entry && !result.terminated) {
                    auto& transition=entry["paths"].back()["globalExitInvariant"]=Json::array();
                    for (auto slot:mutable_scalar_slots) {
                        const auto& region=result.state().regions.at(result.state().global_slots.at(slot));
                        transition.push_back({{"storage",identifiers.find(program.named_storage[slot].name)},
                            {"lifetime","live"},{"value",value_fact(result.state(),region.cells.at(0).value)}});
                    }
                }
            }
            entry["status"]="proved_under_requirements";
            profile_root.status="proved";
            if (source_caller_probe) {
                const auto index=fn.id.index();
                // A descriptive successful inference is not, by itself, a
                // callable CBI contract. Preserve an ordinary native symbol
                // only when the consumer can execute one of the checked
                // structured transition formats. Otherwise retain exact
                // source and the inferred requirements for actual replay.
                if (output.scalar_contracts.contains(index) || output.byte_contracts.contains(index) ||
                    output.record_contracts.contains(index) || output.thread_contracts.contains(index)) {
                    output.verified_source_roots.insert(index);
                } else {
                    output.deferred_source_roots.insert(index);
                    ++deferred_source_caller_obligations;
                    entry["status"]="proved_under_requirements_source_replay";
                    entry["interfaceState"]="symbolic inference succeeded; no executable CBI transition available; actual consumer verifies retained source";
                }
            }
        } catch (Failure& error) {
            if (stop.stop_requested()) { output.cancelled=true; profile_root.status="cancelled"; break; }
            if (source_caller_probe) {
                // No native interface can be established from an incomplete
                // inference. This is not a successful proof of the body:
                // consumers must instantiate and verify its actual source.
                // Do not publish partial contracts from a failed probe.
                const auto index=fn.id.index();
                output.byte_contracts.erase(index);
                output.scalar_contracts.erase(index);
                output.record_contracts.erase(index);
                output.thread_contracts.erase(index);
                verified_requirements.erase(index);
                entry["status"]="deferred_source_caller_obligation";
                entry["interfaceState"]="source-only declaration; no callable native binding; actual consumer must verify the exact source";
                if (error.caller_object_capability) {
                    const auto& requirement=*error.caller_object_capability;
                    const auto* cls=program.find(requirement.type.class_type);
                    entry["callerRequirement"]={{"parameter",requirement.parameter+1},{"path",requirement.path},
                        {"type",cls?identifiers.find(cls->name):std::string_view{}},
                        {"requires","independent complete-object lifetime and destruction authority"},
                        {"origin",location(requirement.origin)}};
                }
                entry["unresolvedProof"]=error.error.message();
                output.deferred_source_roots.insert(fn.id.index());
                ++deferred_source_caller_obligations;
                profile_root.status="deferred";
            } else {
                profile_root.status="unproved";
                entry["status"]="unproved";
                entry["diagnostic"]=error.error.message();
                pending.push_back(std::move(error));
            }
        } catch (const std::exception& error) {
            profile_root.status="unproved";
            entry["status"]="unproved";
            entry["diagnostic"]="state engine could not establish a proof";
            output.diagnostics.emplace_back(core::ErrorCode::StateProofFailed,fn.span,
                std::string("state engine could not establish a proof: ")+error.what());
        }
        summaries.push_back(std::move(entry));
        if (output.diagnostics.size()+pending.size() >= 32) break;
    }
    // Requirement origins are collected from independent function proofs,
    // so source/declaration order cannot decide which call gets blamed.
    const auto same_span=[](SourceSpan a,SourceSpan b) {
        return a.file==b.file && a.offset==b.offset && a.length==b.length;
    };
    for (auto& failure:pending) {
        auto diagnostic=std::move(failure.error);
        // A requirement propagated through wrappers belongs at the
        // outermost actual caller whose independently established contract
        // contains this exact original operation. Do not equate an
        // arbitrary failure in a context-dependent body with a precondition.
        const auto internal_span=diagnostic.span();
        const auto actual=diagnostic.message();
        const auto contains=[](std::string_view text,std::string_view token){return text.find(token)!=std::string_view::npos;};
        const bool completeness_failure=contains(actual,"budget exhausted") || contains(actual,"verifier stack") || contains(actual,"stack exhaustion") ||
            contains(actual,"did not converge") || contains(actual,"not supported") ||
            contains(actual,"unsupported") || contains(actual,"cancelled") ||
            contains(actual,"could not establish a proof");
        std::optional<SourceSpan> caller;
        const Function* callee=nullptr;
        std::vector<std::string> predicates;
        if (!completeness_failure) for (const auto& call:failure.calls) {
            const auto* called=program.find(call.callee);
            if (failure.actual_input_predicate) {
                // A proven forwarding chain is contiguous. A local alias,
                // cast, ambiguous parameter or opaque frame stops it; an
                // outer matching value alone is not evidence of forwarding.
                if (!called || !call.input_parameter || *call.input_parameter>=called->parameters.size()) break;
                const auto index=*call.input_parameter;
                const auto name=std::string(identifiers.find(called->parameters[index].name));
                std::string subject="argument "+std::to_string(index+1)+(name.empty()?"":" ('"+name+"')");
                if (failure.actual_input_predicate->index) {
                    if (!call.index_parameter || *call.index_parameter>=called->parameters.size()) break;
                    const auto position=*call.index_parameter;
                    const auto index_name=std::string(identifiers.find(called->parameters[position].name));
                    subject+=" and index argument "+std::to_string(position+1)+(index_name.empty()?"":" ('"+index_name+"')");
                }
                if (!same_span(call.call,internal_span)) {
                    caller=call.call;callee=called;
                    predicates={subject+": "+failure.actual_input_predicate->predicate};
                }
                continue;
            }
            if (failure.actual_index_predicate || !called || same_span(call.call,internal_span)) continue;
            const auto checked=verified_requirements.find(call.callee.index());
            if (checked==verified_requirements.end()) continue;
            std::vector<std::string> at_origin;
            for (const auto& origin:checked->second)
                if (same_span(origin.span,internal_span) &&
                    std::find(at_origin.begin(),at_origin.end(),origin.message)==at_origin.end())
                    at_origin.push_back(origin.message);
            if (at_origin.empty()) continue;
            // Keep the most specific known predicate if its wording also
            // identifies the actual failing check; otherwise keep all
            // requirements at this operation rather than inventing one.
            auto exact=std::find_if(at_origin.begin(),at_origin.end(),[&](const auto& requirement) {
                return contains(requirement,actual) || contains(actual,requirement);
            });
            if (exact!=at_origin.end()) {
                auto predicate=*exact;at_origin={std::move(predicate)};
            }
            caller=call.call;callee=called;predicates=std::move(at_origin);
        }
        if (caller && callee) {
            core::Error at_call{core::ErrorCode::StateProofFailed,*caller,
                "call to " + std::string(identifiers.find(callee->name)) +
                " does not satisfy inferred requirement: " + actual};
            for (const auto& predicate:predicates)
                at_call.add_label(internal_span,"requirement originates here: " + predicate);
            for (const auto& label:diagnostic.labels()) at_call.add_label(label.span,label.message,label.style);
            for (const auto& note:diagnostic.notes()) at_call.add_note(note);
            for (const auto& help:diagnostic.help()) at_call.add_help(help);
            if (failure.actual_input_predicate) at_call.add_help(failure.actual_input_predicate->help);

            for (const auto& suggestion:diagnostic.suggestions())
                at_call.add_suggestion(suggestion.message,suggestion.insertion_point,suggestion.insertion);
            std::string relevant=actual;
            for (const auto& predicate:predicates) {
                at_call.add_help("Establish before this call: " + predicate);
                relevant+=" "+predicate;
            }
            if (contains(relevant,"ownership") || contains(relevant,"owned resource"))
                at_call.add_help("Pass the live unreleased base address of the resource you own. Do not release the same allocation twice.");
            else if (contains(relevant,"distinct allocation") || contains(relevant,"disjoint") || contains(relevant,"non-overlap"))
                at_call.add_help("Pass distinct, non-overlapping storage identities for the arguments that require them.");
            else if (contains(actual,"null pointer") || contains(actual,"non-null"))
                at_call.add_help("Check that the pointer is not null before calling, and pass storage with the required live lifetime and extent.");
            else if (contains(relevant,"alignment") || contains(relevant,"aligned"))
                at_call.add_help("Pass storage whose alignment meets the required type or native operation.");
            else if (contains(relevant,"initialized"))
                at_call.add_help("Initialize the required live elements before calling; prove the accessed range lies within their bounds.");
            else if (contains(relevant,"byte range") || contains(relevant,"byte offset") ||
                contains(relevant,"index") || contains(relevant,"extent") || contains(relevant,"bounds"))
                at_call.add_help("Check the index and count against the actual live storage extent before calling.");
            else if (contains(relevant,"representable") || contains(relevant,"overflow"))
                at_call.add_help("Guard the input range so the required arithmetic or conversion stays representable.");
            diagnostic=std::move(at_call);
        } else {
            // Context-dependent code may have an actual internal bug or an
            // incomplete proof. Keep its original diagnostic and give the
            // concrete call site as context, not a fictional requirement.
            const auto contextual_call=std::find_if(failure.calls.begin(),failure.calls.end(),[&](const auto& call) {
                const auto* called=program.find(call.callee);
                return called && contextual(*called) && !same_span(call.call,internal_span);
            });
            if (contextual_call!=failure.calls.end())
                diagnostic.add_label(contextual_call->call,"while checking this concrete call; no independent inferred predicate was established");
        }
        if (std::none_of(output.diagnostics.begin(),output.diagnostics.end(),[&](const core::Error& prior) {
            if (!same_span(prior.span(),diagnostic.span()) || prior.message()!=diagnostic.message() ||
                prior.labels().size()!=diagnostic.labels().size()) return false;
            return std::equal(prior.labels().begin(),prior.labels().end(),diagnostic.labels().begin(),[&](const auto& a,const auto& b) {
                return same_span(a.span,b.span) && a.message==b.message && a.style==b.style;
            });
        })) output.diagnostics.push_back(std::move(diagnostic));
    }
    // An actual interpreted path reaching a candidate contradicts the
    // static closure. Do not silently omit a body or certify the artifact.
    for (auto index : disconnected_providers) {
        if (contextual_calls.contains(index)) {
            const auto* fn = program.find(Function::ID{static_cast<u32>(index+1)});
            output.diagnostics.emplace_back(core::ErrorCode::StateProofFailed, fn ? fn->span : SourceSpan{},
                "source-provider reachability classification disagrees with a verified execution path");
        }
    }
    for (auto& entry:summaries) if (entry["status"]=="requires_execution_context") {
        const auto id=entry["id"].get<usize>()-1;
        entry["status"]=contextual_calls.contains(id) ? "checked_in_call_contexts" : "not_reached";
    }
    Json trusted=Json::array();
    for (const auto& [id,p]:primitives) {
        const auto* fn=program.find(Function::ID{static_cast<u32>(id+1)});
        const char* operation="unknown";
        switch (p.kind) {
        case Primitive::Kind::Acquire:operation="acquire";break;
        case Primitive::Kind::Release:operation="release";break;
        case Primitive::Kind::Terminate:operation="terminate";break;
        case Primitive::Kind::Copy:operation="copy";break;
        case Primitive::Kind::ReadString:operation="read_string";break;
        case Primitive::Kind::Fill:operation="fill";break;
        case Primitive::Kind::CompareBytes:operation="compare_bytes";break;
        case Primitive::Kind::Spawn:operation="spawn";break;
        case Primitive::Kind::Join:operation="join";break;
        }
        trusted.push_back({{"function",fn ? identifiers.find(fn->name) : std::string_view{}},
            {"operation",operation},
            {"family",p.family},{"location",fn ? location(fn->span) : Json{}}});
    }
    Json root{{"version",1},{"trustedPrimitives",std::move(trusted)},{"status",output.cancelled?"cancelled":
        !output.diagnostics.empty()?"unproved":deferred_source_caller_obligations?"deferred_source_caller_obligations":"proved"},
        {"scope","experimental scalar, pointer and ordinary scalar-field record state contracts for retained code; class calls checked in executable contexts; disconnected provider definitions are omitted, not proved; explicit placement is an accessible-storage UB boundary"},
        {"deferredUnreachableProviderBodies",disconnected_providers.size()},
        {"deferredSourceCallerObligations",deferred_source_caller_obligations},
        {"functions",std::move(summaries)},{"points",std::move(points)},
        {"localScalarSummaries",{{"bodyEvaluations",scalar_summary_body_evaluations},
            {"exactHits",scalar_summary_exact_hits},{"partitionHits",scalar_summary_partition_hits},
            {"cachedSpecializations",scalar_summary_entries}}},
        {"localLinearSummaries",{{"compiled",linear_summary_builds},{"applications",linear_summary_uses},
            {"elidedOperations",linear_summary_elided}}},
        {"localByteReplayPlans",{{"compiled",byte_replay_builds},{"applications",byte_replay_uses},
            {"elidedOperations",byte_replay_elided}}},
        {"nativeCallbackSummaries",{{"compiled",callback_summary_builds},{"applications",callback_summary_uses},
            {"elidedOperations",callback_summary_elided}}},
        {"threadTransitionSummaries",{{"compiled",thread_summary_builds},{"applications",thread_summary_uses},
            {"elidedOperations",thread_summary_elided}}}};
    if (!immutable_storage.empty()) {
        auto storage=Json::array();
        for (const auto& [slot, bytes] : immutable_storage)
            if (slot<program.named_storage.size() && bytes)
                storage.push_back({{"symbol",program.named_storage[slot].native_symbol},
                    {"bytes",bytes->size()},{"status","verified_readonly_native_payload"}});
        root["verifiedImmutableNativeStorage"]=std::move(storage);
    }
    if (!test_diagnostics.reporters.empty()) {
        auto reporters=Json::array();
        for (auto index:test_diagnostics.reporters) if (const auto* fn=program.find(Function::ID{static_cast<u32>(index+1)}))
            reporters.push_back({{"id",index+1},{"function",identifiers.find(fn->name)},{"location",location(fn->span)}});
        root["testDiagnosticProjection"]={{"reporters",std::move(reporters)},
            {"scope","active serial test/harness step; bounded C-string reads; compiler-owned diagnostic flag only"}};
    }
    output.report=root.dump(-1,' ',false,Json::error_handler_t::replace);
    // Never return a truncated JSON statement as if it were a proof.
    if (output.report.size() > 900000) {
        // Bounded inspection may omit detailed paths, not the measured
        // reuse counters or the distinct outcome of verification itself.
        Json limited{{"status","report_limit"},{"reason","proof report exceeds bounded inspection capacity"},
            {"verificationStatus",root.at("status")},{"localScalarSummaries",root.at("localScalarSummaries")},
            {"localLinearSummaries",root.at("localLinearSummaries")},{"localByteReplayPlans",root.at("localByteReplayPlans")}};
        output.report=limited.dump();
    }
    return std::move(output);
}

Verification verify(const Program& program, const frontend::SourceFileTable& sources,
                    const IdentifierTable& identifiers, const ObjectLayouts& layouts, std::stop_token stop, bool static_contracts, Function::ID test_entry,
                    const std::set<usize>& preserving_tests, const std::vector<HarnessBoundary>& boundaries, const TestDiagnosticProjection& diagnostics, bool executable_target, const std::set<usize>& disconnected_providers,
                    const ImmutableNativeStorage& immutable_storage, bool shared_library_target) {
    return Engine(program,sources,identifiers,layouts,stop,static_contracts,test_entry,preserving_tests,boundaries,diagnostics,executable_target).run(disconnected_providers,immutable_storage,shared_library_target);
}

} // namespace intermediate::proof
