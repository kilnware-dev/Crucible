# Inferred state contracts: experimental first slice

This is implemented compiler work, not a finished memory-safety specification.
Enable it for a workspace profile with:

```yaml
profiles:
  proof:
    optimization: O0
    proofs: true
```

A successful proof profile build emits the ordinary native program. There are
no inserted null checks, bounds checks, locks or automatic resource releases.
An operation that cannot be justified produces CAT1010 before native emission.
Normal profiles are unchanged.

## Construction-based byte lifetimes (preferred experiment)

The explicit byte-lifetime approach does not require the `state.*` attributes
shown below. `new u08(void) @ (address)` establishes a live, uninitialized
byte, with no initialization store. This is ordinary placement construction,
not an assertion that the byte is initialized. The language precondition is
that the entire object representation fits in live, available, suitably
aligned storage. Violating that precondition is undefined behavior, even when
no machine instruction accesses the memory. The proof checker does **not**
prove OS mapping or allocator behavior through this boundary.

The included `examples/construction-proof/main.cb` calls the unannotated
C allocator; on the non-null branch, a canonical `usize` counted loop starts
byte lifetimes. Crucible summarizes this loop as one symbolic range and
emits no loop, initialization stores, proof-state fields, or hidden checks.
The count and pointer are captured from their existing symbolic values. A
corresponding `discard $bytes[index]` counted loop ends the complete range.
The example passes the count to its release wrapper explicitly.

Constructed byte lifetimes carry destruction obligations. A return of the
base storage can transfer that obligation to the caller; a normal scope exit
that still owns a constructed lifetime is rejected. Ending a typed overlay
is required before discarding its providing bytes, and those bytes must be
discarded before a known release. Opaque native calls do not silently
discharge the obligation. This is a check of constructed-object lifetimes,
not proof that an opaque physical allocator actually released external
storage. At normal program return no constructed lifetime may remain.

Inferred proof requirements retain their operation source location. When a
callee is independently verified under a requirement but a concrete caller
fails it, the error is located at the call and the originating operation is
a secondary label. Internal proof failures remain at their original site.

The proof profile supports symbolic byte indexes whose condition proves
`index < size`, inferred byte access requirements across local functions,
initialization of the same symbolic byte, typed scalar placement on a
constructed byte range, explicit scalar destruction, and rejection of
remaining typed objects at byte-range discard. An opaque foreign pointer
return by itself gives no access or extent. Unknown foreign calls do not
regain lost permissions and cannot silently preserve a live trusted resource.
Unannotated native pointer production and explicit handoff of ended byte
lifetimes are deliberately narrow; general foreign effects are not proven.

Existing attributed primitive contracts remain supported for the earlier
proof-profile cases, but the new example uses none. The approved semantic
precondition is distinct from a full proof of physical memory safety.
The verifier now models ordinary non-virtual record fields and structured
arrays with bounded element indexes. Partial byte lifetime ranges, repeated
typed reconstruction (per-object generations), arbitrary symbolic typed
offsets, whole-program foreign aliasing, concurrency and unsized release
inference remain outside this implementation. Unsupported proof cases fail closed.

## State model

A pointer address is not proof of memory access. A state consists of symbolic
value facts and resource identities. The latter distinguish two allocations
or lifetimes even when an underlying address may eventually be reused.

- An allocation establishes a region and an extent. An IR stack allocation
  establishes local scalar/array storage; initialization is tracked separately.
- A dereference requires a live, suitably typed, in-bounds region; a read
  additionally requires initialization. Raw allocated resources support byte
  access in this first slice, not arbitrary constructed-object access.
- An explicit conditional refines the corresponding parameter or numeric
  range in each reachable path. At a call, the callee's transition graph is
  instantiated with the caller's actual symbolic state. An unguarded access
  through a symbolic parameter becomes an inferred live-region requirement.
- A scope exit invalidates local storage. All pointers and references derived
  from that storage refer to the same identity, so later access is rejected.
- Whole-region release requires the correct provenance, base address and,
  where appropriate, exact length. Release invalidates all aliases. Returning
  the base of an owned region transfers responsibility; a scope that leaves a
  live owned region without release or transfer is rejected. Passing the same
  resource to a function that frees one argument and accesses the other is
  rejected; separately proven allocations are accepted.
- Tagged-union success/error paths carry their actual alternative and payload.
  A proven payload's address is tied to the parent's live alternative and
  generation, rather than to an arbitrary byte offset.
- A known direct function pointer applies its target's transition graph.
  Unknown dynamic dispatch is rejected until a verified interface carries a
  sufficient state contract.

The abstract domain deliberately preserves unknowns. A numeric range may have
unknown endpoints. A null test does not manufacture provenance. Numeric
pointer casts can produce raw addresses or sentinels but cannot establish
allocated memory.

## Trusted foreign primitives

Only foreign fixed-signature functions may provide the experimental trusted
metadata. These attributes describe contracts that Crucible cannot prove from
foreign implementation bodies. A false annotation can invalidate a guarantee;
this is the trust boundary, not a general unsafe switch.

For example, the allocation request and release use the same user-selected
family. No function or library names are hard-coded into the proof engine.

```cinnabar
#[ "state.operation": "acquire" ]
#[ "state.family": "heap" ]
#[ "state.extent": 0 ]
#[ "state.failure": "null" ]
#[ "state.writable": true ]
extern "C" fn malloc(usize bytes) -> mut void*;

#[ "state.operation": "release" ]
#[ "state.family": "heap" ]
#[ "state.address": 0 ]
#[ "state.failure": "none" ]
extern "C" fn free(mut void* pointer);
```

Indices are zero-based parameter positions. On success, acquire establishes a
fresh owned region of the specified byte extent. `state.failure` is `null`,
`minus_one` or `none`. Writable storage is explicit; `state.readable`
defaults to true and `state.zero_initialized` defaults to false. A minus-one
sentinel does not imply a non-null success address unless the foreign contract
also establishes that fact (`state.nonnull`). The caller must handle failure
explicitly. Release consumes a live matching allocation, and `state.failure:
"nonzero"` models a conditional i32 result: the allocation stays live on any
nonzero result. Partial unmapping has deliberately not been accepted.

An acquisition may also specify a positive power-of-two `state.alignment`.
`state.alignment_by_extent: true` means that this maximum is guaranteed only
up to the largest power of two that fits the requested extent, rather than
promising maximum alignment for a tiny allocation. This describes the
supported x64 C library `malloc` contracts conservatively (see the [GNU C
Library manual](https://sourceware.org/glibc/manual/latest/html_node/Aligned-Memory-Blocks.html)
and [Microsoft CRT malloc documentation](https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/malloc)).
The actual `clib::malloc` declaration supplies extent, failure, writable and
alignment guarantees; `clib::free` accepts null as an infallible no-op through
`state.null_allowed: true`. Unknown external allocation still carries only
the language's trusted placement preconditions.

Ordinary class placement can establish a separate generation over an existing
byte range. The target backend supplies the exact ABI size and alignment,
including padding. Overlapping live classes, incorrect backing bounds, writes
through bytes overlapping a live class, and early backing release are rejected.
A raw storage-based designation may bind to the current object, while an old
object designation retains its invalidated identity. Complete-local and member
reconstruction use the same lifetime distinction. Destruction follows native
member order; a later destructor cannot read an already destroyed member.

The same metadata can describe the restricted POSIX anonymous-mapping
primitive. Its `state.argument.N` conditions constrain address=null,
protection=read|write, anonymous/private flags (no MAP_FIXED), fd=-1 and offset=0
in the Linux fixture. This is important: an unrestricted mmap contract claiming
every call creates independent writable storage would be wrong. The explicit
`state.operation: "terminate"` contract describes a foreign void function
that never returns; a program may explicitly use such a function for an
unrecoverable error. The compiler does not generate termination calls.

The foreign copy contract identifies the source, destination and extent by
parameter position. It does not specify a resource family. For example:

```cinnabar
#[ "state.operation": "copy" ]
#[ "state.destination": 0 ]
#[ "state.source": 1 ]
#[ "state.extent": 2 ]
#[ "state.overlap": "forbid" ]
extern "C" fn memcpy(mut void* destination, void* source, usize bytes) -> discard mut void*;
```

The same contract with `state.overlap: "allow"` describes memmove. The current
implementation checks concrete bounded byte ranges, including initialization,
and snapshots the source before writes. A complete copy between matching live
scalar objects preserves the value's provenance, including a copied pointer.
Freeing one copy therefore invalidates the other. It does not yet model
arbitrary reconstruction of typed pointers through intermediate raw buffers.
Symbolic parameter-only wrappers infer readable, writable and disjointness
requirements; concrete callers instantiate the actual transition. Non-exact
concrete byte counts and other unsupported representation copies remain rejected.

## Daemon inspection

After a completed build or check of a proof-enabled profile, use
`proofs <target>` in the workspace shell. The revision-owned JSON report
contains function dependencies, path conditions, inferred requirements,
effects, return facts, trusted primitives and before/after facts at source
offsets. The MCP `state_proofs` read-only query accepts a target and optional
revision, function, workspace-relative file and byte offset. A stale/pending
revision is never reported as current. This is an inspection of the completed
proof snapshot, not an automatic test run.

## Boundaries of the current experiment

This is not yet a whole-language soundness result or Rust-equivalent safety
guarantee. Unsupported operations are rejected in the experimental profile,
not treated as proved. The slice supports scalar and pointer state, small bounded paths and loops,
local scalar and structured arrays, ordinary non-virtual record fields and
copies, scalar and pointer lambda captures, direct complete-local consuming
calls and generated non-failing relocation, explicit local destructors,
closed-program global initialization and cleanup, scalar/result payloads, and
explicitly trusted raw-memory resource and copy contracts. General class
placement/reconstruction, subobject relocation, owning result payloads,
arbitrary dynamic calls, recursive fixed points, wide/floating arithmetic,
imported globals and thread interference need additional semantics. The full standard
unique/vector/arena implementations are not claimed verified. Function
contracts are inferred, reported and instantiated from local semantic bodies;
incremental contract caching and CBI export/import of proof certificates are
not yet implemented. Semantic replay and persistent artifact restoration are
disabled only for this experimental profile to prevent reuse of missing proof
metadata. The profile does not silently weaken errors or insert fallback checks.

The next steps are a formally specified proof vocabulary and verifier for object
lifetime transitions; region-based access/interference summaries with reusable
function-granular evidence; and CBI contracts whose validity is bound to the
actual foreign or Cinnabar implementation. General user-defined states should
use that same checked vocabulary, not compiler special cases.

## Ordinary class receiver state and reallocation

The executable-only class slice now tracks ordinary non-overlapping classes
with scalar fields. A field has its own identity within a live parent;
constructor stores, member loads, writes, and references use that identity.
Ending the parent's stack lifetime also ends its field regions. No spelling
of a class, member, or container is special to the verifier.

Private functions with ordinary class-address parameters are interpreted in
their checked executable call contexts rather than supplied an invented
initialized receiver. Unreached bodies are explicitly reported as such, not
independently proved; externally callable and address-taken functions still
need standalone contracts. This is bounded path interpretation, not a
general inferred inductive class summary. Inheritance, unions, aggregate
copy/move, arbitrary class placement, virtual dispatch, unbounded loops,
and concurrency remain outside this slice.

A live byte range stored in a surviving field transfers its destruction
obligation toward the owning caller. Discard invalidates all aliases to that
range. Native allocation/release is still the explicit physical-storage UB
boundary: preserving live Cinnabar bytes does not imply preserving their
numerical values across an opaque call. The byte lifetime and initialized
state remain; numerical values are forgotten. No allocator name is special.

See examples/construction-proof/vector/main.cb: reserving two slots, taking
a reference to the first element, and pushing another preserves the reference.
Reserving one instead forces relocation and rejects the later use, labeling
the mutating call. Taking a fresh reference, a no-op reserve, and an explicit
runtime size-versus-capacity check before push also verify. The regression
suite checks initialized reads, out-of-bounds calls, forgotten destruction,
and references to distinct fields and ended parent lifetimes.

Explicit complete-local `discard $object` and `abandon $object` now end the
same object and subobject lifetimes, with and without destructor evaluation,
respectively. The destruction debt of separately constructed byte storage
survives abandonment of a pointer-bearing shell. Indirect relinquishment
through an ordinary reference/pointer cannot acquire responsibility for an
already-owned local, as specified by direct-relocation-responsibility.
Diagnostics for unsupported lifetime operations and explicit endpoints use
the actual source operation span instead of the entire containing function.

Ordinary record state now includes nested class fields and non-virtual
base subobjects. A record value carries an initialized snapshot of its
constituent values and provenance, and a store writes that snapshot into a
distinct object. These semantic identities do not depend on ABI padding.
The concrete executable call verifier also instantiates ordinary by-value
record arguments. Class/array combinations, general moves, virtual dispatch,
and exported aggregate contracts remain separate coverage work.


## Bounded concurrent state transitions

Native thread primitives may describe a spawn and join transition using
`state.operation`, `state.family`, `state.handle`, `state.entry`,
`state.context`, `state.failure` and fixed NULL arguments. No function name
is hardcoded. The first implemented signature is the Linux x64 pthread
shape, with one active child, a known C ABI callback body, a complete scalar
local or NULL context, and a NULL callback result. It is not a general
thread/lock specification or an installed standard library contract.

The verifier symbolically interprets the child from the spawn snapshot,
collecting read/write effects on its context. The parent cannot observe the
child's resulting value before a successful join. Shared reads can coexist;
conflicting accesses, ending the context lifetime, unknown external alias
access and opaque concurrent effects are rejected. A valid join requires
the handle identity (ordinary copies preserve it) and publishes the child
snapshot. Failed spawn confers no handle evidence; failed join retains the
outstanding child and its interference constraints. Normal program exit
requires no outstanding child. Explicit process termination ends all threads.

This is deliberately conservative: no shared heap/record graph, globals,
TLS, arbitrary callback return values, nested or multiple child threads,
mutexes, atomics or detached threads yet. Unsupported child foreign calls
and parent foreign calls during execution are rejected rather than being
assumed safe. No native synchronization or checks are inserted. The focused
Linux tests execute real pthread calls, reject races and unchecked joins,
and compare proof-enabled and ordinary native artifacts byte for byte.


The pointer-handle variant supports the Windows system ABI thread callback
and the CreateThread / WaitForSingleObject / CloseHandle shapes with fixed
arguments. Successful creation produces an opaque native handle identity,
not dereferenceable storage. Successful wait publishes the checked child
state, and successful close ends the separate handle resource lifetime.
Failure retains the outstanding obligation; ordinary exit cannot leak either
an active child or a native handle. The binary still uses native OS calls.
The Windows example is `examples/thread-proof` (one scalar context; uncomment
one of the pre-join alias accesses to see the verifier reject a race).


## Inferred value transitions in CBI

Proof-enabled static libraries may publish typed value-only leaf transitions
in the artifact-paired CBI `STATE-SCALAR-1` extension. Only verified ordinary
scalar functions without foreign calls, pointer values, global state, or
unresolved requirements participate. Each transition contains a conservative
box of possible input values and result range or preserved input identity.
The producer and decoder check complete input-domain coverage, bound the
representation, and validate actual signatures. Consumers intersect the
cases with caller facts, preserve symbolic input identity where established,
and keep the distinct possible result paths. The actual native archive is
still the linked implementation; this is not textual proof-report parsing.
CBI correctness, including pairing with the native artifact, is a trusted
producer boundary, not a cryptographic proof against malicious libraries.
Unsupported ordinary imports continue to fail closed. No checks are emitted.
The independent producer/consumer regression checks real bounds and identity,
rejects bad index, unverified archive, incomplete/mismatched contract and
wrong native artifact, checks rich source-backed interfaces, and compares
native output with verification disabled.

## Structured foreign state contracts

An attribute can now hold a recursively structured compile-time table. The
foreign boundary uses one `state` table, with named parameter roles, a nested
`arguments` table and actual literal success/failure values. For example,
`"failure": nullptr` is a null pointer result, not a string naming a mode;
`"success": 0` is an exact status value and its complement represents failure.
Role and argument names resolve against the declaration, not its parameter
order. The older flat fixture form is still understood during migration, but
library declarations use the structured form.

The spawn/join implementation infers handle representation from the declared
result or output role, validates a callback against its actual declared
function signature, and accepts independently named fixed arguments. No
Windows-specific operation or API signature is selected in the compiler.
A joined pointer-handle is closed through the ordinary resource-release
transition. Generic abstract events (acquire, release, spawn, join, memory
copy, etc.) remain explicit trusted foreign state vocabulary, not arbitrary
external machine code proven from its signature.

The actual `clib` and `windows` source providers carry the contracts. The
ThreadProof example imports those providers and contains no proof attributes.
The current native-thread model covers the scalar-context subset only: the
higher-level standard thread implementation (heap packets, captured graphs,
thread-ID output, synchronization, detach and atomics) still requires more
verification work. Normal builds retain the OS API behavior.

Proof errors no longer append a generic runtime-check disclaimer. Null,
unknown, wrongly typed and ended class-object accesses now have distinct
messages with actual type names; thread conflicts distinguish reads, writes
and lifetime ends and label the spawn site. Fixed argument diagnostics name
the called function and its actual parameter.


## Symbolic byte-range effects

Runtime-sized byte operations no longer require a fixed enumerable byte
count. A span may be covered by the same symbolic allocation extent, a
proved comparison against that extent, or bounded arithmetic. Initialization
facts track a byte-range start and length (including its original symbolic
identity); a full allocation fill establishes complete initialization. A
partial fill/copy establishes only its actual prefix, and subsequent reads
need a range proof. Symbolic copies check initialized source ranges and
non-overlap where required, then conservatively forget possibly changed
numeric cells rather than manufacture pointer provenance. The existing
exact typed scalar copy preserves provenance. In mixed parameter/concrete
contexts, base-range requirements may be inferred and actual callers are
checked as before. Unknown raw/typed representations and unproved aliasing
are not silently admitted. Lifetime end or a new placement clears affected
range evidence. Native tests exercise runtime full and partial fill, copy,
compare, uninitialized or out-of-range operations, bounded stack storage,
and large non-enumerated ranges.
