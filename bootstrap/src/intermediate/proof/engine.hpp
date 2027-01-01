#pragma once

#include "intermediate/proof/state_proof.hpp"
#include "intermediate/proof/state.hpp"
#include "core/intrinsic.hpp"
#include <nlohmann/json.hpp>
#include <cstdint>

namespace intermediate::proof {

class Failure : public std::exception {
public:
    core::Error error;
    struct CallOrigin { Function::ID callee; SourceSpan call; std::optional<usize> input_parameter, index_parameter; };
    std::vector<CallOrigin> calls;
    // A diagnostic witness, never an inferred assumption or acceptance rule.
    struct InputWitness {
        Id symbol{}, region{};
        AddressKind kind{};
        Interval offset;
        Nullness nullness{Nullness::Unknown};
        Liveness alive{Liveness::Unknown};
        RegionKind region_kind{};
        Type designation_type, object_type;
        Id owner{}, storage{}, extent_symbol{}, alignment_symbol{};
        Interval extent;
        std::optional<i64> alignment;
        bool storage_ended{}, discarded{}, foreign_consumed{}, exposed{}, initialized_all{}, initialization_forgotten{}, readable{}, read_only{}, declared_bytes{};
        std::vector<std::pair<i64,Type>> cells; // exact initialized cell shape, bounded by input_witness
        // A pointer dereference normally lowers through a reference
        // designation; that is the same input, not a local reinterpret cast.
        // Match only the same actual pointee and do not widen authority.
        static bool same_designation(Type incoming,Type current) {
            if (incoming==current) return true;
            if (incoming.class_type!=current.class_type || incoming.pointer_depth!=1 || current.pointer_depth!=1 ||
                incoming.reference_access==3 || current.reference_access==3) return false;
            const auto writable=[](Type type) {
                return type.reference_access==2 || (!type.reference_access && type.mutable_pointee());
            };
            return !writable(current) || writable(incoming);
        }
        bool same_input(const InputWitness& current) const {
            return symbol==current.symbol && region==current.region && kind==current.kind && offset==current.offset &&
                same_designation(designation_type,current.designation_type) &&
                (nullness==Nullness::Unknown || nullness==current.nullness) &&
                alive==current.alive && region_kind==current.region_kind && object_type==current.object_type &&
                owner==current.owner && storage==current.storage && extent_symbol==current.extent_symbol &&
                alignment_symbol==current.alignment_symbol && extent==current.extent && alignment==current.alignment &&
                storage_ended==current.storage_ended && discarded==current.discarded && foreign_consumed==current.foreign_consumed &&
                exposed==current.exposed && initialized_all==current.initialized_all && initialization_forgotten==current.initialization_forgotten &&
                readable==current.readable && read_only==current.read_only && declared_bytes==current.declared_bytes && cells==current.cells;
        }
    };
    struct IndexWitness {
        Id symbol{};
        Type type;
        Interval interval;
        bool operator==(const IndexWitness&) const = default;
    };
    struct ActualInputPredicate { InputWitness input; std::optional<IndexWitness> index; std::string predicate; std::string help; };
    bool actual_index_predicate{}; // an unmatched local/ambiguous index cannot become a caller predicate
    std::optional<ActualInputPredicate> actual_input_predicate;
    // This is a caller-bound unsupported capability, not a proof of an
    // invalid operation and not permission to ignore arbitrary failures.
    struct CallerObjectCapability {
        usize parameter{};
        std::string path;
        Type type;
        SourceSpan origin{};
    };
    std::optional<CallerObjectCapability> caller_object_capability;
    explicit Failure(core::Error value) : error(std::move(value)) {}
};

struct Primitive {
    enum class Kind { Acquire, Release, Terminate, Copy, ReadString, Fill, CompareBytes, Spawn, Join, Output, Scalar };
    Kind kind{};
    std::string family;
    usize address_parameter{};
    usize source_parameter{};
    usize context_parameter{};
    bool thread_pointer_handle{};
    std::optional<usize> thread_output_parameter; // optional independent scalar output on successful spawn
    i64 status_literal{};
    bool status_exact_success{true};
    bool may_overlap{};
    bool length_result{};
    bool program_cleanup{};
    std::optional<usize> extent_parameter;
    enum class FailureKind { Null, MinusOne, None, NonZero };
    FailureKind failure{FailureKind::None};
    bool zero_initialized{};
    bool writable{};
    bool readable{true};
    bool nonnull{};
    bool null_allowed{};
    std::optional<i64> alignment;
    std::optional<usize> alignment_parameter;
    bool extent_multiple_of_alignment{};
    bool nonzero_extent{};
    bool alignment_by_extent{};
    struct ArgumentCondition { usize index{}; bool null{}; i64 number{}; };
    std::vector<ArgumentCondition> conditions;
};

struct ExecutionProfile;

class Engine {
    const Program& program;
    const frontend::SourceFileTable& sources;
    const IdentifierTable& identifiers;
    const ObjectLayouts& layouts;
    std::stop_token stop;
    Verification output;
    using Json = nlohmann::json;
    Json summaries = Json::array();
    Json points = Json::array();
    std::vector<Function::ID> call_stack;
    usize steps{}, paths{};
    bool optional_source_inference{}; // native binding optimization only; actual roots keep full proof budget
    usize independent_object_inference_probe_depth{}; // no new ownership obligations in speculative loop replay
    ExecutionProfile* profile{}; // opt-in diagnostics only, scoped to run()
    usize state_trace_next_step{}; // opt-in, reset on each proof root
    void project_closed_call(Outcome&,Id,const std::vector<Value>&);
    usize projected_regions{},projected_symbols{};
    // Proof-root monotone history, independent of optional native-borrow
    // tracking and of any path/snapshot/summary merge. IDs shared by sibling
    // paths can only conservatively retain extra state, never grant access.
    std::set<Id> projection_exposed_regions,projection_mutable_exposures;
    bool projection_ambiguous_observer{};
    void note_projection_exposure(const State&,const std::vector<Value>&);
    std::uintptr_t native_stack_low{},native_stack_high{};
    bool record_points{};
    bool static_contracts{};
    bool executable_target{};
    const ImmutableNativeStorage* verified_native_storage{}; // exact archive receipts, borrowed only during run()
    bool native_borrows_available{};
    // Closed-process abnormal termination also depends on observer
    // exposure, even when no borrowed native storage is modeled.
    bool native_abort_isolation_available{};
    Function::ID test_entry;
    const std::set<usize>& preserving_tests;
    const std::vector<HarnessBoundary>& harness_boundaries;
    const TestDiagnosticProjection& test_diagnostics;
    std::map<usize, Primitive> primitives;
    struct RetryTrace { std::vector<Id> loads, waits; };
    RetryTrace* retry_trace{}; // actual read-only retry observations, scoped to proof replay
    // Scoped to one speculative ordinary source receiver-call step.
    // No external call or untracked mutation can participate.
    struct ReceiverTrace {
        Id receiver{}, length{}, capacity{}, data{}, backing{}, rank{}, first_new_id{};
        usize length_writes{}, byte_writes{};
    };
    ReceiverTrace* receiver_trace{};
    // Candidate relation for recursive native window dispatch. It is scoped
    // to actual source replay inside a phase induction; no ordinary native
    // call can use the hypothesis. The creating operation must still prove
    // the whole phase and lifecycle before acceptance.
    struct NativeWindowRecurrence {
        using CellKey=std::pair<Id,i64>;
        const State* invariant{};
        const std::set<CellKey>* mutable_cells{};
        std::set<CellKey>* generalized_inputs{};
        std::vector<Value> actual_arguments;
        Id owner{}, hwnd{};
    };
    NativeWindowRecurrence* native_window_recurrence{};
    bool exact_window_reentrant_dispatch(const Function&) const;
    std::vector<Outcome> provisional_window_reentrant_dispatch(const Function&,State,const std::vector<Value>&,SourceSpan);
    // Reusable, compiler-verified value transitions remain process-local.
    // Neither external contracts nor caller memory participate in these keys.
    using IntegerBits = std::array<u64,2>;
    struct ActiveInvocation {
        Function::ID function;
        std::vector<std::optional<IntegerBits>> exact_arguments;
        std::optional<usize> ranking_parameter;
        int ranking_direction{};
    };
    std::vector<ActiveInvocation> active_invocations;
    std::set<usize> recursive_functions;
    std::optional<std::pair<usize,usize>> recursive_budget_start;
    struct LocalScalarSummary {
        std::map<std::vector<IntegerBits>,IntegerBits> exact;
        std::optional<u32> argument_relevance; // exact source graph, never a caller State key
        bool partition_attempted{};
        std::optional<ScalarContract> partition;
    };
    std::map<usize,bool> closed_scalar_functions;
    std::map<usize,LocalScalarSummary> local_scalar_summaries;
    usize scalar_summary_body_evaluations{}, scalar_summary_exact_hits{}, scalar_summary_partition_hits{};
    usize scalar_summary_entries{}, scalar_partition_probe_depth{};
    // Ordered source-derived transitions: local scratch storage is proven
    // non-escaping and forwarded; actual external reads/writes are replayed
    // against the caller's current state with the same domain operations.
    struct LinearAction { const I* instruction{}; intermediate::Value::ID forwarded; };
    struct LinearSummary {
        std::vector<LinearAction> actions;
        usize elided{};
        bool writes_external{}, thread_transition{};
        std::set<usize> spawn_callback_parameters;
    };
    std::map<usize,std::optional<LinearSummary>> linear_summaries;
    // Native callback summaries are compiled from the actual retained
    // implementation, never imported as a statement of its effects.
    std::map<usize,std::optional<LinearSummary>> callback_summaries;
    // Extraction-only plans: never substitute these for ordinary source calls.
    std::map<usize,std::optional<LinearSummary>> native_wait_forwarding_summaries;
    usize linear_summary_builds{}, linear_summary_uses{}, linear_summary_elided{};
    usize callback_summary_builds{},callback_summary_uses{},callback_summary_elided{};
    usize thread_summary_builds{},thread_summary_uses{},thread_summary_elided{};
    // A bounded source-only control-flow plan for ordinary void byte
    // forwarding wrappers. Local scalar temporaries are forwarded, but the
    // exact source branch and actual native representation transition run
    // against every caller's present state. No inferred CBI is substituted.
    struct ByteReplayBlock {
        std::vector<LinearAction> actions;
        const Function::BasicBlock::Terminator* term{};
        usize target{},alternate{},elided{};
    };
    struct ByteReplayPlan { std::vector<ByteReplayBlock> blocks; };
    std::map<usize,std::optional<ByteReplayPlan>> byte_replay_plans;
    usize byte_replay_builds{},byte_replay_uses{},byte_replay_elided{};

public:
    Engine(const Program& p, const frontend::SourceFileTable& s,
           const IdentifierTable& i, const ObjectLayouts& native_layouts, std::stop_token token, bool contracts,
           Function::ID proof_root, const std::set<usize>& preserved, const std::vector<HarnessBoundary>& boundaries, const TestDiagnosticProjection& diagnostics, bool is_executable)
        : program(p), sources(s), identifiers(i), layouts(native_layouts), stop(token), static_contracts(contracts), executable_target(is_executable),
          test_entry(proof_root), preserving_tests(preserved), harness_boundaries(boundaries), test_diagnostics(diagnostics) {}
    Verification run(const std::set<usize>& disconnected_providers,
        const ImmutableNativeStorage& immutable_storage, bool shared_library_target);

private:
    [[noreturn]] void fail(SourceSpan span, std::string message) const;
    static std::optional<Failure::InputWitness> input_witness(const State&, const Value&);
    std::optional<Failure::IndexWitness> index_witness(const State&, const Value&) const;
    [[noreturn]] void fail_input_predicate(const State&, const Value&, SourceSpan, std::string message,
        std::string predicate, std::string help, const Value* index=nullptr) const;

    [[noreturn]] void undestroyed(SourceSpan exit, const State&, Id region, std::string message) const;
    [[noreturn]] void overwritten_resource(SourceSpan later, const State&, Id region, std::string message) const;

    void guard_native_stack(SourceSpan span) const;
    void budget(SourceSpan span);
    K builtin(Type type) const;
    std::optional<i64> size(Type type) const;
    std::optional<i64> native_size(Type type) const;
    std::optional<i64> native_alignment(Type type) const;
    std::optional<i64> proved_alignment(const State&,const Region&) const;
    Interval numeric_type_range(Type type) const;
    bool scalar(Type type) const;
    bool record(Type type) const;
    bool generated_sum_payload_record(Type type) const;
    void check_generated_sum_payload_destination(State&,Id source,const Value& destination,Id frame,SourceSpan,bool lexical_transfer=false);
    bool structured_array(Type type) const;
    Value array_element_address(State&, const Value&, Type, usize, SourceSpan);
    Value field_address(State&, const Value&, Type, usize, SourceSpan);
    void check_scalar_lifetime(const State& state,const Value& pointer,SourceSpan span) const;
    Value bind_scalar_lifetime(const State& state,Value pointer,Type type) const;
    Value resolve_designation(const State&, const Value&, Type) const;
    bool contextual(const Function&) const;
    void end_stack(State&,Id,SourceSpan);
    std::optional<Id> infer_independent_record_overlay(State&,const Value&,Type,SourceSpan);
    void thread_access(State&,Id,bool,SourceSpan,bool lifetime=false,AccessMode mode=AccessMode::Ordinary);
    std::set<usize> contextual_calls;
    bool byte_type(Type type) const;
    std::string describe(const State&, const Value&) const;
    std::string describe_region(const State&, Id) const;
    Json location(SourceSpan) const;
    Json value_fact(const State&, const Value&) const;
    void point(const Function&, const State&, const Frame&, const I&, bool after = false);
    Value symbolic_input(State&,Type,usize index,std::string path,SourceSpan);
    Value symbolic_parameter(State&, const Function::Parameter&, usize index);
    void register_primitives();
    Interval read_string(State&, const Value&, SourceSpan);
    std::vector<Outcome> report_test_diagnostic(const Function&, State, const std::vector<Value>&, SourceSpan);
    std::optional<Json> preservation_value(const State&, const Value&) const;
    std::optional<Json> preservation_region(const State&, const Region&) const;
    PreservationSnapshot capture_preservation(const State&, Id excluded = 0) const;
    void check_preservation(State&, const PreservationSnapshot&, SourceSpan);
    std::vector<Outcome> primitive_call(const Function&, State, const std::vector<Value>&, Id, SourceSpan);
    void require_read_bytes(State&,const Value&,const Value&,SourceSpan);
    void require_native_elements(State&,const Value&,const Value&,bool,SourceSpan);
    void observe_element_output(State&,const Value&,const Value&,const Value&,bool,SourceSpan);
    void require_native_disjoint(State&,const Value&,const Value&,SourceSpan);
    std::optional<AffineBound> require_terminated_elements(State&,const Value&,bool,SourceSpan);
    void observe_terminated_mutation(State&,const Value&,const std::optional<AffineBound>&,SourceSpan);
    void observe_cstring(State&,const Value&,const std::vector<Value>&,SourceSpan);
    void observe_borrowed_value(State&,const Value&,SourceSpan);
    void native_scalar_resource(State&,Frame&,const Function&,const std::vector<Value>&,SourceSpan);
    void require_writable_bytes(State&,const Value&,const Value&,SourceSpan);
    void observe_byte_output(State&,const Value&,const Value&,const Value&,SourceSpan);
    void require_output_count(State&,const Value&,SourceSpan);
    void observe_transfer_count(State&,const Value&,const Value&,const Value&,bool,SourceSpan);
    void native_synchronous_handle(State&,Frame&,const Value&,core::Intrinsic,SourceSpan);
    void native_opaque_use(State&,Frame&,const Value&,const Value*,core::Intrinsic,SourceSpan);
    void native_handle_output(State&,Frame&,const Value&,std::optional<bool>,bool,SourceSpan);
    void native_opaque_object(State&,Frame&,const Function&,const std::vector<Value>&,SourceSpan);
    std::vector<Outcome> native_window_class_operation(State,Frame&,const Function&,core::Intrinsic,const std::vector<Value>&,SourceSpan);
    void native_retained_storage(State&,Id,bool,bool,SourceSpan,AccessMode);
    void observe_cstring_length(State&,const Value&,const Value&,SourceSpan);
    static bool equal_symbols(const State&,Id,Id);
    std::optional<Id> cstring_relative_terminator(const State&,const Region&,i64,const Value&) const;
    void expire_native_borrows(State&,Id preserve_frame,Id preserve_region,SourceSpan);
    bool internal_source_global(const State&,Id) const;
    void expose_native_arguments(State&,const std::vector<Value>&,Id source_global_publication=0,
        bool block_publication_only=false);
    void invalidate_native_borrow_aliases(State&,Id,SourceSpan);
    void observe_native_output(State&,const Value&,std::optional<bool>,SourceSpan);
    std::vector<Outcome> apply_primitive(const Function&, const Primitive&, State, const std::vector<Value>&, Id, SourceSpan,const Value* observed=nullptr);
    bool byte_wrapper(const Function&) const;
    std::optional<ByteContract> infer_byte_contract(const Function&,const std::vector<Value>&,const std::vector<Outcome>&) const;
    std::vector<Outcome> imported_byte_call(const Function&,const ByteContract&,State,const std::vector<Value>&,Id,SourceSpan);

    std::optional<Json> record_type_witness(Type) const;
    std::optional<std::string> infer_record_contract(const Function&) const;
    Function checked_record_program(const Function&,const std::string&,SourceSpan) const;
    std::vector<Outcome> imported_record_call(const Function&,const std::string&,State,const std::vector<Value>&,Id,SourceSpan);
    std::optional<ScalarContract> infer_scalar_contract(const Function&, const std::vector<Value>&, const std::vector<Outcome>&) const;
    std::optional<ScalarContract> project_scalar_contract(const Function&,const std::vector<Value>&,const std::vector<Outcome>&) const;
    bool closed_scalar_function(const Function&);
    std::optional<std::vector<Outcome>> reuse_scalar_summary(const Function&,State&,const std::vector<Value>&,SourceSpan);
    bool native_wait_forwarding_target(const Function&) const;
    const LinearSummary* linear_summary(const Function&,bool native_callback=false,bool wait_forwarding=false);
    const ByteReplayPlan* byte_replay_plan(const Function&);
    std::vector<Outcome> apply_byte_replay(const Function&,const ByteReplayPlan&,State,const std::vector<Value>&,Id,SourceSpan);
    std::optional<ThreadContract> infer_thread_contract(const Function&,bool wait_forwarding=false);
    std::vector<Outcome> imported_thread_call(const Function&,const ThreadContract&,State,const std::vector<Value>&,Id,SourceSpan);
    std::vector<Outcome> apply_linear_summary(const Function&,const LinearSummary&,State,const std::vector<Value>&,SourceSpan,bool native_callback,Id caller_frame);
    void check_call_inputs(const Function&,State&,const std::vector<Value>&,SourceSpan);
    void check_call_result(const Function&,Outcome&,Id frame_id);
    std::vector<Outcome> imported_scalar_call(const Function&, const ScalarContract&, State, const std::vector<Value>&, SourceSpan);
    bool exact_nonretaining_strlen(const Function&) const;
    bool exact_system_arrow_query(const Function&) const;
    bool exact_thread_dpi_context(const Function&) const;
    void require_thread_dpi_context(const State&,const std::vector<Value>&,SourceSpan) const;
    void require_system_arrow_query(const State&,const std::vector<Value>&,SourceSpan) const;
    bool exact_nonretaining_memset(const Function&) const;
    bool exact_nonretaining_utf8_conversion(const Function&) const;
    bool exact_default_aligned_crt_effect(const Function&,bool release) const;
    bool exact_scoped_window_query(const Function&) const;
    void require_scoped_window_query(State&,const Function&,const std::vector<Value>&,SourceSpan);
    bool native_window_retainable_scalar(const State&,const Value&) const;
    bool unsupported_crt_callback_configuration(const Function&) const;
    void require_default_aligned_crt_effect(State&,const std::vector<Value>&,bool release,SourceSpan);
    void require_nonretaining_utf8_conversion(State&,const std::vector<Value>&,SourceSpan);
    std::vector<Outcome> invoke(const Function&, State, const std::vector<Value>& args,
        Id caller_frame, SourceSpan call_span);
    std::vector<Outcome> run_program(const Function&, State, const std::vector<Value>& args);
    struct LoopExit { State state; Frame frame; Function::BasicBlock::ID block; };
    struct ProgressProbe { Function::BasicBlock::ID header; bool entered{}; std::vector<LoopExit> backedges; };
    usize progress_probe_depth{};
    std::vector<Outcome> execute(const Function&, State, Frame, Function::BasicBlock::ID, usize, ProgressProbe* = nullptr);
    bool summarize_actual_progress_loop(const Function&,const State&,const Frame&,Function::BasicBlock::ID,std::vector<Outcome>&);
    bool valid_integral_array_run(Type,const Value::IntegralArrayRun&) const;
    std::optional<i64> integral_array_run_value(Type,const Value::IntegralArrayRun&,i64) const;
    bool compact_integral_array_storage(const State&,const Region&) const;
    void check_complete_integral_array_access(State&,const Value&,Type,bool,SourceSpan,AccessMode);
    const Value* compact_integral_array(const State&,const Region&) const;
    bool summarize_affine_indexed_array_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&);
    bool summarize_integral_suffix_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&,std::vector<LoopExit>&);
    bool summarize_class_lifetime_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&,std::vector<LoopExit>&);
    bool summarize_class_relocation_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&,std::vector<LoopExit>&);
    std::optional<Value> uniform_class_probe(const Function*,Type,const Value*,SourceSpan);
    bool input_class_destructor_probe(const Function*,Type,SourceSpan);
    bool class_tail_contains(const State&,const Region&,i64 offset) const;
    Value materialize_class_tail(State&,Id backing,i64 offset,Type pointer_type,SourceSpan);
    bool summarize_scalar_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&,std::vector<LoopExit>&,bool early=false,bool recursive_arithmetic=false,bool allow_uniform_fill=true,bool* attempted_fill=nullptr);
    bool summarize_readonly_retry_loop(const Function&,State&,Frame&,Function::BasicBlock::ID&,std::vector<Outcome>&);
    void instruction(const Function&, const I&, State&, Frame&);
    std::vector<Outcome> call(const Function&, State, const std::vector<Value>&, Id, SourceSpan);
    void leave_frame(State&, Id frame, Id caller, const Value& result, SourceSpan, bool terminated);
    void access(State&, const Value&, Type, bool write, SourceSpan, AccessMode mode=AccessMode::Ordinary);
    void store(State&, const Value&, const Value&, Type, SourceSpan, AccessMode mode=AccessMode::Ordinary);
    Value load(State&, const Value&, Type, SourceSpan, AccessMode mode=AccessMode::Ordinary);
    bool assume(State&, const Value&, bool, SourceSpan);
    Value binary(State&, const I&, const Value&, const Value&);
    Value convert(State&, const I&, const Value&);
    Value offset(State&, const I&, const Value&, const Value&);
    std::optional<bool> compare(const State&, K, const Value&, const Value&) const;
    bool covered(const State&, const Region&, const Address&, i64 width) const;
    std::optional<AffineBound> inferred_loop_read_bound(const State&,const Region&,const Address&,i64 width) const;
    bool initialized_range(const State&,const Region&,const Address&,i64 width) const;
    bool typed_prefix_covers(const State&, const Region&, const Address&, i64 width) const;
    std::optional<AffineBound> typed_prefix_index(const State&, const Address&, i64 stride) const;
    bool typed_prefix_initialized(const State&, const Region&, const Address&, i64 width) const;
    bool counted_extent_fits(const State&, const Region&, const AffineBound& count, i64 stride) const;
    void reuse_retired_scalar_bytes(Region&,i64,i64,SourceSpan);
    void typed_prefix_transition(State&, const Value&, const Value& count, Type, bool begin, SourceSpan, bool counted=true);
    void lifetime_transition(State&, Frame&, const Function::LifetimeTransition&);
    void invalidate(State&, Id, SourceSpan);
    void checked_mutex_operation(const Function&,State&,const std::vector<Value>&,SourceSpan);
    void validate_mutex_exit(const State&,SourceSpan);
    void widen_mutex_region(State&,Id,SourceSpan);
    void abstract_address_sync(const Function&,State&,Frame&,const std::vector<Value>&,SourceSpan);
    std::vector<Outcome> abstract_thread_call(const Function&,State,Frame&,const std::vector<Value>&,SourceSpan);
    void require_module_loader_isolation(const State&,SourceSpan);
    void require_module_loader_arguments(const State&,const Frame&,const std::vector<Value>&,SourceSpan);
    std::vector<Outcome> abstract_module_call(const Function&,State,Frame&,const std::vector<Value>&,SourceSpan);
    void release(State&, const Primitive&, const std::vector<Value>&, SourceSpan);
};

} // namespace intermediate::proof
