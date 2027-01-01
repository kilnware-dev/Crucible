#pragma once

#include "intermediate/program.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace intermediate::proof {

using I = Function::Instruction;
using K = frontend::Token::Kind;
using Term = Function::BasicBlock::Terminator;
using Id = u64;

// An interval is a conservative set of possible values. Unknown is never
// treated as a witness. Wide integer facts have a separate mathematical
// interval; this projection is used for offsets and portable CBI contracts.
struct Interval {
    i64 low = std::numeric_limits<i64>::min();
    i64 high = std::numeric_limits<i64>::max();
    bool low_known{}, high_known{};
    Interval() = default;
    Interval(i64 l, i64 h, bool lk = true, bool hk = true) : low(l), high(h), low_known(lk), high_known(hk) {}
    bool bounded() const { return low_known && high_known; }
    bool exact() const { return bounded() && low == high; }
    bool operator==(const Interval&) const = default;
    static Interval constant(i64 v) { return {v, v}; }
};

// Mathematical affine bounds over immutable integer symbols. They describe
// proof-state intervals, not evaluated machine arithmetic. Non-wrapping
// source arithmetic may be decomposed into these terms; other values are
// retained as opaque symbols.
struct AffineBound {
    std::map<Id,i64> terms;
    i64 constant{};
    bool operator==(const AffineBound&) const = default;
};
enum class AddressKind { Unknown, Null, Sentinel, Region };
struct Address {
    AddressKind kind{AddressKind::Unknown};
    Id region{};
    Interval offset{0, 0};
    std::optional<usize> sum_member; // semantic tag/payload slot, never a byte offset
    u64 sum_generation{};
    Id offset_symbol{}; // scalar or mathematical byte-offset identity relative to the base
    // A designation formed while a scalar object is live bears that
    // object's generation; a raw backing address carries no such witness.
    Id scalar_lifetime{};
    i64 scalar_origin{};
    // A homogeneous prefix alias captures its origin and the latest
    // lifetime epoch at formation; later suffix retirements, not growth,
    // invalidate this designation if they can overlap that origin.
    std::shared_ptr<const AffineBound> prefix_origin;
    bool operator==(const Address&) const = default;
};

struct Value {
    Type type;
    Address address;
    Interval range;
    struct WideBounds { std::array<u64,3> low{},high{}; };
    std::shared_ptr<const WideBounds> wide_range; // signed 129-bit mathematical endpoints
    std::optional<std::array<u64,2>> integer_bits; // exact up-to-128-bit integer representation
    std::optional<u64> float_bits; // exact IEEE representation, otherwise unknown
    Id symbol{}; // preserves identity through loads/copies for branch refinement
    Id diagnostic_pointer_slot{}; // actual local pointer load provenance, diagnostics only
    Id diagnostic_pointer_origin{}; // identity across pointer copies/reborrows, never proof provenance
    bool diagnostic_pointer_origin_blocked{}; // a changed designation must not inherit the previous input
    SourceSpan abstract_origin{}; // where a proof-only field fact was established
    Function::ID function; // statically known indirect-call target
    std::optional<usize> alternative;
    std::shared_ptr<Value> payload;
    std::shared_ptr<std::map<i64,Value>> array_elements;
    // Immutable exact scalar-array value snapshot:
    // index = first_index - index_step*t, value = first_value + value_step*t,
    // 0 <= t < count. No pointer/lifetime identity is encoded in it.
    struct IntegralArrayRun {
        static constexpr usize override_limit=64; // bound copy-on-write precision, not proof iteration
        i64 first_index{},index_step{},count{},first_value{},value_step{};
        bool operator==(const IntegralArrayRun&) const = default;
    };
    std::optional<IntegralArrayRun> integral_array_run;
    std::shared_ptr<std::map<usize,Value>> record_elements;
    bool array_initialized{};
    // A comparison refers to symbolic values by ID. Its condition can
    // refine an originating parameter without inserting a runtime check.
    struct Condition {
        K operation{K::none};
        Id left{}, right{};
        bool operator==(const Condition&) const = default;
    };
    std::optional<Condition> condition;
    // Symbolic integer identity. no_wrap certifies mathematical arithmetic
    // (including nonzero modulo divisor); K::none is a value-preserving cast.
    struct NumericOrigin { K operation{K::none}; Id left{},right{}; bool no_wrap{}; bool operator==(const NumericOrigin&) const = default; };
    std::optional<NumericOrigin> numeric_origin;
    // Strict preservation witness only: immutable aggregate snapshots must
    // retain shared identity; newly rebuilt but equal snapshots may decline.
    bool operator==(const Value&) const = default;
};

enum class RegionKind { Parameter, Stack, Resource, Global, Literal, External };
enum class Liveness { Unknown, Live, Dead };
enum class Nullness { Unknown, Null, NonNull };
struct Cell {
    Type type;
    Value value;
    bool operator==(const Cell&) const = default;
};
struct Region {
    RegionKind kind{};
    Liveness alive{Liveness::Unknown};
    Nullness nullness{Nullness::Unknown};
    std::optional<bool> all_ones_address; // native pointer representation, not a backing or lifetime identity
    bool native_synchronous{}; // proved blocking native I/O capability, never memory backing
    bool native_inheritable{}; // actual native handle capability, not a byte permission
    bool native_module_lease{}; // distinct loader reference-count lease, never host storage
    bool native_process_instance{}; // actual GetModuleHandleW(nullptr) observation only
    bool native_thread_dpi_context{}; // actual SetThreadDpiAwarenessContext result only
    bool native_system_arrow{}; // actual LoadCursorW(null, IDC_ARROW) observation only
    std::optional<usize> parameter;
    std::string parameter_path; // semantic path within a root argument, not a byte offset
    bool parameter_typed_lifetime{}; // pointer-range facts alone do not prove a class lifetime
    Id owner_frame{};
    Id storage_frame{}; // physical lifetime of an original stack allocation
    Id backing{}; // original storage identity after reconstruction
    i64 backing_offset{}; // byte offset in the original backing
    Id occupant{}; // latest replacement lifetime in this original storage
    bool storage_ended{};
    bool placement_object{};
    bool lexical_replacement_storage{}; // ordinary owning local generation in its original physical slot
    Id parent{}; // semantic field subregion; never an inferred byte layout
    std::map<usize,Id> fields;
    Interval extent{0, std::numeric_limits<i64>::max(), true, false};
    Id extent_symbol{};
    std::optional<i64> alignment;
    Id alignment_symbol{}; // proved power of two, captured at acquisition
    bool alignment_by_extent{};
    Type object_type;
    std::string family; // nonempty only for a trusted resource origin
    bool read_only{};
    bool readable{true};
    bool initialized_all{};
    bool initialization_forgotten{}; // native output replaced unknown prior byte representation
    struct InitializedRange { i64 offset{}; Interval count; Id count_symbol{}; bool operator==(const InitializedRange&) const = default; };
    std::vector<InitializedRange> initialized_ranges;
    std::optional<i64> literal_first_nul;
    // Trusted borrowed foreign character representation, distinct from
    // allocation ownership and placement construction. The symbol denotes
    // a guaranteed zero byte with initialized readable prefix through it.
    struct TerminatedString {
        Id length; bool first; Id preserve_frame{};
        // Each observed strlen result is a first terminator relative to its
        // exact source offset. A later observation may share the same base
        // first terminator, or find an earlier zero than a mere upper bound.
        struct Suffix { Id length{}, terminator{}; bool operator==(const Suffix&) const = default; };
        std::map<i64,Suffix> suffixes;
        bool operator==(const TerminatedString&) const = default;
    };
    std::optional<TerminatedString> terminated_string;
    bool borrowed_value{}; // read-only native scalar, lifetime bounded by native observations
    bool native_exposed{}; // actual or conservatively published native reachability
    // Nonzero only when every exposure was publication through this exact
    // source-owned global. An actual native argument or ambiguous publication
    // irreversibly clears the witness while leaving native_exposed true.
    Id native_global_publication{};
    bool native_global_publication_blocked{}; // actual/ambiguous observation is monotone
    bool compact_array_blocked{}; // exact scalar array storage escaped; never reinstall compact facts

    bool failure_storage{}; // compiler-owned heap storage for a raised payload
    bool failure_released{}; // backing release is separate from logical lifetime end
    u64 sum_generation{};
    std::map<i64, Cell> cells;
    std::map<Id, Cell> symbolic_cells;
    // Lifetime declarations are distinct from backing memory and value
    // initialization. External address origins carry no automatic access.
    bool requires_explicit_backing{}; // modeled native results have no implicit placement trust
    bool declared_bytes{};
    bool discarded_range{};
    SourceSpan invalidating_call{};
    SourceSpan explicit_end_origin{};
    // Diagnostic-only witness; never grants ownership or changes acceptance.
    SourceSpan owner_overwrite_origin{};
    Id owner_overwrite_replacement{};
    SourceSpan alias_assignment_origin{}; // diagnostics only, not a proof fact
    Id alias_assignment_slot{}, first_release_slot{};
    SourceSpan abandonment_origin{};
    SourceSpan construction_origin{}; // first explicit byte-lifetime obligation
    bool foreign_consumed{};
    std::map<i64, Type> objects;
    std::map<i64,Id> object_regions; // live independent class overlays
    std::map<i64, Type> ended_objects; // retired byte ranges not yet reconstructed
    std::map<i64, Id> scalar_lifetimes; // exact placed scalar object generations
    // A counted trivial placement loop establishes every member of one
    // homogeneous prefix, without allocating a proof object per element.
    // The accessible range and contiguous initialized prefix are separate.
    // Retired suffix intervals retain epochs for older aliases.
    struct TypedPrefix {
        Type type;
        AffineBound count;
        AffineBound initialized;
        Id generation{}; // current lifetime epoch
        bool operator==(const TypedPrefix&) const = default;
    };
    struct RetiredPrefix {
        AffineBound first,last;
        Id generation{};
        bool operator==(const RetiredPrefix&) const = default;
    };
    std::optional<TypedPrefix> typed_prefix;
    // Native executable main receives this borrowed CRT argument vector.
    // The count is the actual argc symbol, not an independently inferred
    // pointer extent or owned construction debt. Its elements are immutable
    // for the supported readonly main signature.
    Id native_entry_argv_count{};
    Id native_entry_string_source{}; // actual argv vector identity
    bool native_entry_argv_invalidated{}; // sticky even without optional native-borrow tracking
    std::vector<RetiredPrefix> retired_prefixes;
    bool retired_typed_prefix{};
    // Contiguous live class range [first,end). Materialized elements
    // retain individual identities and state, overriding a verified
    // default prototype. An opaque incoming range has no invented
    // prototype: its per-element transition is a caller obligation.
    struct ClassTail {
        Type type;
        i64 first{};
        Interval end;
        Id end_symbol{};
        Value prototype;
        bool opaque_input{};
        bool operator==(const ClassTail&) const = default;
    };
    std::optional<ClassTail> class_tail;
    bool class_range_known{}; // an ended range cannot be inferred live again
    struct NativeOpaqueObject {
        Class::ID domain;
        Id generation{};
        std::set<Id> retained_storage,retained_handles;
        bool handles_installed{};
        bool operator==(const NativeOpaqueObject&) const = default;
    };
    std::optional<NativeOpaqueObject> native_opaque;
    bool has_objects() const { return !objects.empty() || typed_prefix.has_value() || class_tail.has_value() || native_opaque.has_value(); }
    // A release of another unclassified parameter may also have invalidated
    // this parameter. A subsequent access requires distinct provenance.
    std::set<Id> possible_releases;
    // Representative of an arbitrary element in a read-only input-array
    // induction, scoped to the speculative iteration. Its physical offset
    // is not known and must never be treated as an exact byte address.
    Id quantified_index{};
    bool quantified_read_origin{};
    bool operator==(const Region&) const = default;
};

enum class AccessMode { Ordinary, Binding, Atomic, NativeOpaque };

struct State {
    // Outstanding known children share this machine's region identities.
    // The verified slice allows disjoint scalar contexts and exclusive
    // owned heap graphs. TLS is bound independently for each callback.
    struct ChildEffect {
        Id handle_symbol{}, handle_region{}, context{};
        std::string family;
        bool reads{}, writes{}, atomic_reads{}, atomic_writes{};
        SourceSpan spawn_span{};
        Region after;
        std::set<Id> graph_roots;
        std::set<Id> shared_mutex_regions;
        std::map<Id,Region> graph_after;
    };
    std::vector<std::shared_ptr<const ChildEffect>> children;
    bool has_children() const { return !children.empty(); }
    const ChildEffect* shared_context(Id id) const {
        if (!id) return nullptr;
        for (const auto& child:children) if (child->context==id) return child.get();
        return nullptr;
    }
    Id child_first_id{}, child_context{};
    Id current_thread_identity{}; // zero denotes the original program thread
    std::map<Id,Id> native_thread_observations; // actual u32 result symbol -> logical thread lifetime

    Function::ID child_entry; // exact callback role established by spawn
    std::set<Id> child_graph_roots, child_graph_regions;
    std::set<Id> child_shared_mutex_regions;
    // Explicit, checked association; identities remain the original physical
    // stack regions. A capability is held only by this analyzed thread.
    struct Mutex { std::set<Id> protected_regions; };
    std::map<Id,Mutex> mutexes;
    std::map<Id,Id> protected_by;
    std::set<Id> held_mutexes;
    std::map<Id,Id> pending_mutex_acquires; // actual atomic observation symbol -> guard
    std::set<std::pair<Id,Id>> lock_order;
    bool shared_mutex_region(Id id) const {
        if (child_shared_mutex_regions.contains(id)) return true;
        return std::any_of(children.begin(),children.end(),[&](const auto& child) {
            return child->shared_mutex_regions.contains(id);
        });
    }
    bool child_reads{}, child_writes{}, child_atomic_reads{}, child_atomic_writes{};
    std::map<Id, Region> regions;
    std::set<Id> borrowed_native_regions; // active borrowed native region identities
    // Integral native handles retain generation identity through ordinary
    // value copies; numeric equality/reuse never resurrects a retired one.
    struct NativeScalarResource {
        Class::ID domain;
        Id owner_frame{};
        bool live{}, readable{}, writable{};
        u64 revision{};
        SourceSpan origin;
    };
    std::map<Id,NativeScalarResource> native_scalar_resources;
    // Opaque facts are separate from physical storage and keyed by the
    // observed handle identity plus its declared proof-only field.
    struct AbstractFieldFact {
        Value value;
        SourceSpan origin;
        std::vector<Id> possible_writers;
    };
    std::map<std::pair<Id,usize>,AbstractFieldFact> abstract_fields;
    std::set<std::pair<Id,Id>> abstract_distinct;
    std::map<usize,Id> global_slots;
    // A native call receiving a callable address may retain a way to re-enter
    // source globals. Do not invent later publication-only provenance.
    bool native_unknown_global_observer{};
    bool compact_array_unknown_observer{}; // unresolved native observation defeats future compact array facts
    // Monotone process-wide evidence of a native observer potentially
    // reaching Cinnabar state before abnormal process termination.
    bool native_abort_observer{};
    struct GlobalCleanup { Function::ID function; usize slot{}; SourceSpan span; };
    std::vector<GlobalCleanup> global_cleanup;
    bool running_program{};
    bool normal_termination{}; // non-returning normal exit requests program cleanup
    // A library entry may run repeatedly after its checked initializer.
    // Only certified immutable storage survives in this context.
    bool independent_library_globals{};
    std::map<Id,Id> pending_relinquish; // complete local -> responsibility-bearing frame
    // Path-local evaluated immutable integer expressions: typed operation,
    // two exact constants or immutable SSA symbols. A result identity carries
    // only the facts of its actual evaluation along this same proof path.
    std::map<std::array<u64,6>,Id> integer_expression_values;
    bool integer_expression_correlation_disabled{};
    // Native class atoms retain exactly one observed callback identity. A
    // token is not backing memory and does not prove a callback invocation.
    struct NativeWindowClass {
        Function::ID entry;
        Id instance_symbol{};
        Type instance_type;
        bool operator==(const NativeWindowClass&) const = default;
    };
    std::map<Id,NativeWindowClass> native_window_classes;
    bool native_window_class_effect{};
    // Exact value-preserving casts of an observed atom, including the
    // pointer-width integer representation passed to Win32 (no backing).
    std::map<Id,Id> native_window_class_encodings;
    std::map<Id, Value> symbols;
    std::map<Id, Interval> intervals;
    // Exact finite unions of bounded integral intervals for immutable SSA
    // input symbols. Their hull is always in intervals. The extra witness
    // may be forgotten, never silently inherited by a replacement interval.
    std::map<Id,std::vector<Interval>> integer_disjunctions;
    struct UnaryScalarCase { Interval input; i64 result{}; bool operator==(const UnaryScalarCase&) const = default; };
    struct UnaryScalarRelation {
        Id input{};
        std::shared_ptr<const std::vector<UnaryScalarCase>> cases;
        bool operator==(const UnaryScalarRelation&) const = default;
    };
    // A verified, closed, total unary scalar function contributes one
    // immutable input/result relation, not an eager branch for each category.
    std::map<Id,UnaryScalarRelation> unary_scalar_relations;
    std::vector<std::string> assumptions;
    std::vector<std::string> requirements;
    struct RequirementOrigin { SourceSpan span; std::string message; };
    std::vector<RequirementOrigin> requirement_origins;
    std::vector<std::string> effects;
    std::vector<ByteEffect> inferred_byte_effects;
    // Path-local caller obligations for an independent complete-object
    // destruction. These are source inference evidence only; region IDs
    // are revision-local and are never serialized as a callable CBI.
    struct InferredIndependentObjectEnd {
        usize parameter{};
        std::string parameter_path;
        Type type;
        Id raw_backing{};
        SourceSpan origin{};
        bool completed{};
    };
    std::map<Id,InferredIndependentObjectEnd> inferred_independent_object_ends;
    std::set<std::pair<Id, Id>> disjoint;
    std::set<std::pair<Id, Id>> less_equal;
    std::map<Id,usize> parameter_symbols;
    // Scalar members of original by-value input records are stable symbolic
    // values too, but are not standalone argument indexes for CBI contracts.
    std::set<Id> parameter_member_symbols;
    std::set<std::pair<Id, Id>> strict_less; // directed symbolic comparisons
    // A scaled or composed address offset is a mathematical expression,
    // not a fabricated machine integer SSA result.
    std::map<Id,AffineBound> pointer_offsets;
    Id next_id{1};
    // Function parameters owned by the top-level symbolic invocation. Its
    // callers may instantiate the resulting requirements; closed roots may not.
    bool infer_requirements{true};
    // Only the actual independent source-root evaluator grants permission
    // to infer a new complete-object destruction requirement. A speculative
    // helper that creates its own symbolic State does not inherit it.
    bool infer_independent_object_end{};
    // During one speculative inductive iteration, only stable incoming
    // parameter values may bound a newly inferred *read-only* byte range.
    // Other numeric/lifetime inference stays disabled in the widened state.
    std::set<Id> loop_read_bounds;
    // A quantified read models arbitrary incoming element values, not the
    // unknown result of a preceding parameter mutation. Keep the initial
    // readonly slice conservative across any possible external write.
    bool quantified_read_ok{true};

    Id fresh() { return next_id++; }
    Id remember_offset(AffineBound bound) {
        for (const auto& [id,existing]:pointer_offsets) if (existing==bound) return id;
        const auto id=fresh();pointer_offsets.emplace(id,std::move(bound));return id;
    }
    bool quantified_read_input(Id id) const {
        for (;id;id=regions.at(id).parent)
            if (regions.at(id).quantified_read_origin) return true;
        return false;
    }
    bool inferred_array_subobject(Id id) const {
        for (;id;id=regions.at(id).parent) {
            const auto& region=regions.at(id);
            if (region.kind==RegionKind::Parameter &&
                (region.quantified_read_origin || (region.backing && region.parent==region.backing))) return true;
        }
        return false;
    }
    Value remember(Value v) {
        v.symbol = fresh();
        if (v.type.pointer_depth && (!v.diagnostic_pointer_origin || v.diagnostic_pointer_origin_blocked)) {
            v.diagnostic_pointer_origin=v.symbol;
            v.diagnostic_pointer_origin_blocked=false;
        }
        symbols.emplace(v.symbol, v);
        if (!v.type.pointer_depth) intervals.emplace(v.symbol, v.range);
        return v;
    }
    Interval extent(const Region& r) const {
        if (r.terminated_string) {
            auto at=intervals.find(r.terminated_string->length);
            if (at!=intervals.end()) {
                const auto n=at->second;
                auto result=r.extent;
                if (n.low_known) {result.low=n.low==std::numeric_limits<i64>::max()?n.low:n.low+1;result.low_known=true;}
                if (n.high_known && n.high<std::numeric_limits<i64>::max()) {result.high=n.high+1;result.high_known=true;}
                return result;
            }
        }
        if (r.extent_symbol) if (auto at = intervals.find(r.extent_symbol); at != intervals.end()) return at->second;
        return r.extent;
    }
    AddressKind observed_address_kind(const Address& address) const {
        if (address.kind==AddressKind::Region && !address.sum_member && !address.offset_symbol &&
            address.offset.exact() && address.offset.low==0) {
            const auto& region=regions.at(address.region);
            if (region.nullness==Nullness::Null) return AddressKind::Null;
            if (region.all_ones_address.value_or(false)) return AddressKind::Sentinel;
        }
        return address.kind;
    }
    void set_interval(Id id,Interval value) {
        integer_disjunctions.erase(id);
        // Unknown replacement is not a refinement. Forget any relation
        // involving the replaced symbolic fact; when its input is replaced,
        // also conservatively forget the result's derived marginal range.
        for (auto at=unary_scalar_relations.begin();at!=unary_scalar_relations.end();) {
            if (at->first==id || at->second.input==id) {
                if (at->first!=id) {
                    const auto result=at->first;
                    integer_disjunctions.erase(result);
                    if (const auto found=symbols.find(result);found!=symbols.end()) intervals.insert_or_assign(result,found->second.range);
                }
                at=unary_scalar_relations.erase(at);
            } else ++at;
        }
        intervals.insert_or_assign(id,value);
    }
    bool refine_disjunction_local(Id id,std::vector<Interval> allowed) {
        const auto known=intervals.find(id);
        if (known==intervals.end()) return false;
        for (auto& range:allowed) {
            if (!range.bounded()) return false;
            if (known->second.low_known) range.low=std::max(range.low,known->second.low);
            if (known->second.high_known) range.high=std::min(range.high,known->second.high);
        }
        std::erase_if(allowed,[](const auto& range){return range.low>range.high;});
        std::sort(allowed.begin(),allowed.end(),[](const auto& a,const auto& b){return a.low<b.low;});
        std::vector<Interval> normalized;
        for (auto range:allowed) {
            if (!normalized.empty() && (range.low<=normalized.back().high ||
                (normalized.back().high<std::numeric_limits<i64>::max() && range.low==normalized.back().high+1)))
                normalized.back().high=std::max(normalized.back().high,range.high);
            else normalized.push_back(range);
        }
        if (const auto prior=integer_disjunctions.find(id);prior!=integer_disjunctions.end()) {
            std::vector<Interval> intersections;
            usize a=0,b=0;
            while (a<normalized.size() && b<prior->second.size()) {
                const auto& left=normalized[a];const auto& right=prior->second[b];
                const Interval overlap{std::max(left.low,right.low),std::min(left.high,right.high)};
                if (overlap.low<=overlap.high) intersections.push_back(overlap);
                if (left.high<right.high) ++a;else ++b;
            }
            normalized=std::move(intersections);
        }
        if (normalized.empty()) return false;
        intervals.insert_or_assign(id,Interval{normalized.front().low,normalized.back().high});
        if (normalized.size()==1) integer_disjunctions.erase(id);
        else integer_disjunctions.insert_or_assign(id,std::move(normalized));
        return true;
    }
    std::vector<Interval> bounded_integer_domain(Id id) const {
        if (const auto found=integer_disjunctions.find(id);found!=integer_disjunctions.end()) return found->second;
        if (const auto found=intervals.find(id);found!=intervals.end() && found->second.bounded()) return {found->second};
        return {};
    }
    bool scalar_relation_mentions(Id id) const {
        return unary_scalar_relations.contains(id) || std::any_of(unary_scalar_relations.begin(),unary_scalar_relations.end(),[&](const auto& entry) {
            return entry.second.input==id;
        });
    }
    std::vector<UnaryScalarCase> feasible_scalar_cases(Id result) const {
        std::vector<UnaryScalarCase> feasible;
        const auto at=unary_scalar_relations.find(result);
        if (at==unary_scalar_relations.end() || !at->second.cases) return feasible;
        const auto inputs=bounded_integer_domain(at->second.input),results=bounded_integer_domain(result);
        for (const auto& branch:*at->second.cases) {
            if (std::none_of(results.begin(),results.end(),[&](const auto& range){return branch.result>=range.low && branch.result<=range.high;})) continue;
            for (const auto& input:inputs) {
                const Interval overlap{std::max(input.low,branch.input.low),std::min(input.high,branch.input.high)};
                if (overlap.low<=overlap.high) feasible.push_back({overlap,branch.result});
            }
        }
        return feasible;
    }
    // Relations are stars from plain integer inputs to distinct categorical
    // result symbols. Intersect their exact marginal sets until stable.
    // Every change strictly removes cases or endpoints, never adds a value.
    bool propagate_scalar_relations() {
        bool changed;
        do {
            changed=false;
            for (const auto& [result,relation]:unary_scalar_relations) {
                const auto before_input=bounded_integer_domain(relation.input),before_result=bounded_integer_domain(result);
                const auto cases=feasible_scalar_cases(result);
                if (cases.empty()) return false;
                std::vector<Interval> inputs,outputs;
                for (const auto& branch:cases) {inputs.push_back(branch.input);outputs.push_back(Interval::constant(branch.result));}
                if (!refine_disjunction_local(relation.input,std::move(inputs)) || !refine_disjunction_local(result,std::move(outputs))) return false;
                changed|=before_input!=bounded_integer_domain(relation.input) || before_result!=bounded_integer_domain(result);
            }
        } while(changed);
        return true;
    }
    bool install_scalar_relation(Id input,Id result,std::vector<UnaryScalarCase> cases) {
        if (!input || input==result || cases.empty() || !intervals.contains(input) || !intervals.contains(result) ||
            unary_scalar_relations.contains(result) || unary_scalar_relations.contains(input) || scalar_relation_mentions(result) ||
            std::any_of(cases.begin(),cases.end(),[](const auto& branch){return !branch.input.bounded() || branch.input.low>branch.input.high;})) return false;
        unary_scalar_relations.emplace(result,UnaryScalarRelation{input,std::make_shared<const std::vector<UnaryScalarCase>>(std::move(cases))});
        return propagate_scalar_relations();
    }
    bool refine_disjunction(Id id,std::vector<Interval> allowed) {
        return refine_disjunction_local(id,std::move(allowed)) && (!scalar_relation_mentions(id) || propagate_scalar_relations());
    }
    bool narrow_interval(Id id,Interval value) {
        if (!integer_disjunctions.contains(id)) {
            if (const auto old=intervals.find(id);old!=intervals.end()) {
                if (old->second.low_known && (!value.low_known || old->second.low>value.low)) {value.low=old->second.low;value.low_known=true;}
                if (old->second.high_known && (!value.high_known || old->second.high<value.high)) {value.high=old->second.high;value.high_known=true;}
            }
            if (value.bounded() && value.low>value.high) return false;
            intervals.insert_or_assign(id,value);return !scalar_relation_mentions(id) || propagate_scalar_relations();
        }
        const auto& prior=integer_disjunctions.at(id);
        Interval bounded{value.low_known?value.low:prior.front().low,value.high_known?value.high:prior.back().high};
        return refine_disjunction(id,{bounded});
    }
    bool exclude_disjunctive_value(Id id,i64 value) {
        const auto ranges=bounded_integer_domain(id);
        if (ranges.empty()) return true;
        std::vector<Interval> remaining;
        for (const auto& range:ranges) {
            if (value<range.low || value>range.high) remaining.push_back(range);
            else {
                if (range.low<value) remaining.emplace_back(range.low,value-1);
                if (range.high>value) remaining.emplace_back(value+1,range.high);
            }
        }
        return refine_disjunction(id,std::move(remaining));
    }
    bool excludes_disjunctive_value(Id id,i64 value) const {
        const auto at=integer_disjunctions.find(id);
        return at!=integer_disjunctions.end() && std::none_of(at->second.begin(),at->second.end(),[&](const auto& range) {
            return value>=range.low && value<=range.high;
        });
    }
    Interval interval(const Value& v) const {
        if (v.symbol) if (auto at = intervals.find(v.symbol); at != intervals.end()) return at->second;
        return v.range;
    }
    // Compose directed mathematical inequalities without enumerating values.
    // A strict proof must contain a strict edge. Bound the graph traversal;
    // failure to find a path is never a proof of its negation.
    bool proves_order(Id lower,Id upper,bool strict) const {
        if (!lower || !upper) return false;
        if (lower==upper) return !strict;
        if (strict_less.contains({lower,upper}) || (!strict && less_equal.contains({lower,upper}))) return true;
        std::vector<std::pair<Id,bool>> pending{{lower,false}};
        std::set<std::pair<Id,bool>> visited;
        for (usize index=0;index<pending.size() && visited.size()<4096;++index) {
            const auto [node,has_strict]=pending[index];
            if (!visited.emplace(node,has_strict).second) continue;
            const auto follow=[&](const auto& edges,bool edge_strict) {
                for (auto it=edges.lower_bound({node,Id{0}});it!=edges.end() && it->first==node;++it) {
                    const bool ordered=has_strict || edge_strict;
                    if (it->second==upper && (!strict || ordered)) return true;
                    if (!visited.contains({it->second,ordered}) && pending.size()<8192)
                        pending.emplace_back(it->second,ordered);
                }
                return false;
            };
            if (follow(strict_less,true) || follow(less_equal,false)) return true;
        }
        return false;
    }
    void require(std::string text, SourceSpan span = {}) {
        if (span.file && std::none_of(requirement_origins.begin(),requirement_origins.end(),[&](const RequirementOrigin& origin) {
            return origin.span.file==span.file && origin.span.offset==span.offset && origin.span.length==span.length && origin.message==text;
        })) requirement_origins.push_back({span,text});
        if (std::find(requirements.begin(), requirements.end(), text) == requirements.end())
            requirements.push_back(std::move(text));
    }
};

// Proof-runner snapshots survive forks of the interpreter state. Store
// immutable serialized value witnesses, not shared mutable Value payloads.
struct PreservationSnapshot {
    std::map<Id,std::optional<std::string>> witnesses;
    std::map<Id,std::string> native_scalar_witnesses;
    std::map<std::pair<Id,usize>,std::optional<std::string>> abstract_witnesses;
    std::map<usize,Id> global_slots;
    bool native_unknown_global_observer{};
    bool compact_array_unknown_observer{}; // unresolved native observation defeats future compact array facts
    // Monotone process-wide evidence of a native observer potentially
    // reaching Cinnabar state before abnormal process termination.
    bool native_abort_observer{};
    std::vector<State::GlobalCleanup> global_cleanup;
    std::map<Id,Id> pending_lifetimes;
    std::map<Id,State::NativeWindowClass> native_window_classes;
    Id excluded{}, diagnostic{};
};
struct Frame {
    Id id{};
    std::vector<Value> arguments;
    // The lexical helper sees only its own arguments. Validation of proof
    // effects still names the containing native model's original arguments.
    std::vector<Value> abstract_native_arguments;
    std::set<Id> abstract_native_field_addresses, abstract_native_field_values;
    // The true native result is observed once per modeled path.
    std::optional<Value> abstract_observation;
    std::vector<usize> abstract_string_inputs;
    std::set<Id> abstract_resource_requirements;
    std::set<std::pair<Id,Id>> abstract_byte_output_inputs;
    std::set<std::pair<Id,Id>> abstract_byte_read_inputs;
    std::set<Id> abstract_count_outputs;
    std::set<Id> abstract_initialized_outputs; // actual native scalar output pointers observed on this path
    std::set<Id> abstract_owned_handle_outputs;
    std::set<std::pair<Id,usize>> abstract_opaque_storage_inputs,abstract_opaque_lifetime_inputs;
    std::map<std::pair<Id,Id>,std::pair<Id,std::set<Id>>> abstract_handle_array_inputs;
    std::vector<std::pair<Value,Value>> abstract_element_reads,abstract_element_writes;
    bool abstract_utf8_conversion_checked{},abstract_utf8_conversion_observed{};
    bool abstract_aligned_crt_checked{},abstract_aligned_crt_release{},abstract_aligned_crt_transition{};
    bool abstract_scoped_synchronous_io_checked{};
    bool abstract_system_arrow_query_checked{},abstract_thread_dpi_context_checked{};
    bool abstract_nonretaining_fill_checked{},abstract_nonretaining_fill_observed{};
    std::optional<Value> abstract_nonretaining_fill_result;
    bool abstract_thread_transition{};
    bool abstract_thread_guarded{}; // actual native result participates in a path guard
    bool abstract_module_isolated{}; // direct loader claim, rechecked at native observation
    bool abstract_module_transition{}; // one acquire/release transition per native observation
    std::optional<State::NativeWindowClass> abstract_window_registration;
    Id abstract_window_class_token{};
    bool abstract_window_class_transition{};
    bool abstract_isolated_queue_seed_checked{},abstract_isolated_queue_seed_observed{};
    std::vector<std::pair<Value,std::optional<AffineBound>>> abstract_terminated_reads,abstract_terminated_writes;
    SourceSpan abstract_call_site{};
    std::vector<SourceSpan> abstract_branch_origins;
    std::map<usize, Value> values;
    std::map<usize, usize> visits;
    // Path-local witness for an exact finite concrete traversal only.
    // nullopt permanently disables the fallback on this path/header.
    std::map<usize,std::optional<i64>> exact_loop_rank;

    std::map<usize,std::shared_ptr<const PreservationSnapshot>> harness_snapshots;
};

// State's Value name deliberately differs from the semantic IR value ID.
inline Value lookup(const Frame& frame, intermediate::Value::ID id) {
    if (!id) return {};
    return frame.values.at(id.index());
}
inline void assign(Frame& frame, intermediate::Value::ID id, Value value) {
    if (id) frame.values.insert_or_assign(id.index(), std::move(value));
}

struct AbstractHelperContext {
    std::vector<SourceSpan> branch_origins;
    std::set<Id> native_field_values;
    std::vector<usize> string_inputs;
    std::set<Id> resource_requirements;
    std::set<std::pair<Id,Id>> byte_output_inputs;
    std::set<std::pair<Id,Id>> byte_read_inputs;
    std::set<Id> count_outputs;
    std::set<Id> initialized_outputs;
    std::set<Id> owned_handle_outputs;
    std::set<std::pair<Id,usize>> opaque_storage_inputs,opaque_lifetime_inputs;
    std::map<std::pair<Id,Id>,std::pair<Id,std::set<Id>>> handle_array_inputs;
    std::vector<std::pair<Value,Value>> element_reads,element_writes;
    std::vector<std::pair<Value,std::optional<AffineBound>>> terminated_reads,terminated_writes;
    bool thread_transition{},thread_guarded{};
};
struct SuspendedStatePacket;
class SuspendedStateStorage;

// An outcome may transport an exact encoded state without opening it at each
// caller boundary. Active interpretation always obtains an ordinary State.
class OutcomeState {
public:
    OutcomeState()=default;
    OutcomeState(State value) : storage(std::move(value)) {}
    State& get();
    const State& get() const;
private:
    friend class SuspendedStateStorage;
    void restore() const;
    mutable State storage;
    mutable std::shared_ptr<const SuspendedStatePacket> packet;
};

struct Outcome {
    OutcomeState path; Value result; bool terminated{}; SourceSpan exit_span{};
    std::optional<AbstractHelperContext> abstract_helper_context;
    State& state() { return path.get(); }
    const State& state() const { return path.get(); }
};

// std::vector's initializer_list constructor copies its const elements, even
// when the State was moved into the Outcome. A known single transition can
// give its complete state to the result without a second full graph copy.
inline std::vector<Outcome> single_outcome(Outcome outcome) {
    std::vector<Outcome> result;
    result.push_back(std::move(outcome));
    return result;
}

inline bool is_pointer(Type type) { return type.pointer_depth != 0; }
inline bool same_object_type(Type a, Type b) {
    a.reference_access = b.reference_access = 0;
    a.mutable_pointers = b.mutable_pointers = 0;
    return a == b;
}
inline std::optional<i64> add(i64 a, i64 b) {
    if ((b > 0 && a > std::numeric_limits<i64>::max() - b) ||
        (b < 0 && a < std::numeric_limits<i64>::min() - b)) return {};
    return a + b;
}
inline std::optional<i64> multiply_nonnegative(i64 a, i64 b) {
    if (a < 0 || b < 0 || (b && a > std::numeric_limits<i64>::max() / b)) return {};
    return a * b;
}
inline std::pair<Id, Id> pair(Id a, Id b) { return std::minmax(a,b); }
} // namespace intermediate::proof
