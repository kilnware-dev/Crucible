# Cinnabar executable tests

## Native project tests

A Cinnabar executable target can include ordinary test functions next to
application code. The current Crucible tool convention is the presence of
the string attribute key `"test"`; no metadata value is required:

```cb
#["test"]
fn arithmetic() -> bool {
    return 2 + 2 == 4;
}

fn main(i32 argc, char** argv) -> i32 {
    return 0;
}
```

Enable test inclusion in a build profile independently of optimization:

```yaml
profiles:
  debug:
    optimization: O0
    tests: true
  release:
    optimization: O2
    tests: false
  release-tests:
    optimization: O2
    tests: true
```

After building the executable target in a test-enabled profile, issue
`run --inline app` or `run --tests app` in the Crucible shell
(replace `app` with the target name). Both launches use the same published
executable; selecting tests does not rebuild or relink. The existing
`check` action still performs semantic validation. Each test reports PASS
or FAIL; an unsuccessful test run returns a nonzero process exit code.

The initial convention accepts directly compiled, non-template free
functions with an explicit `fn() -> bool` result and no raised failures.
Tests share a process and global state, so a crash stops the remaining tests.
With `tests: false`, unused test-only functions are not emitted; ordinary
references and native/exported ABI obligations are preserved. An omitted
`tests` option preserves previous build behavior. Library-only targets
and compile-rejection/process-isolation testing are not replaced by this mode.

## Fast proof regression checks in one native process

Development builds (`BUILD_TESTING=ON` or `CRUCIBLE_BUILD_CONFORMANCE=ON`)
embed the existing conformance runner directly in the compiler. From the
bootstrap directory, configure the usual Release preset and build the dedicated
suite target once:

```text
cmake --preset release
cmake --build --preset release --target CrucibleTestSuite
..\.build\release\bootstrap\crucible.exe test-suite --jobs 8
```

This runs the full embedded catalog: expected successful compilation, native
runtime exit/output checks and expected diagnostics. On other platforms use
the corresponding compiler path. Runtime witnesses execute their own isolated
native artifacts, but compilation and diagnostics run inside this single
compiler invocation, never in per-case compiler subprocesses. No additional
compiler/test executable is needed; production builds can omit the catalog.

To run only the proof regression lane:

```text
crucible test-suite --proof-regressions --jobs 8
```

The existing `crucible_test --conformance` and standalone
`crucible_conformance` commands remain available for compatibility.

This selects the source fixtures marked `state-proofs = true` in the embedded
conformance catalog. Positive fixtures use `check = true`; negative fixtures
specify the expected structured `reject` diagnostic. Both are semantic checks,
not native fixture builds or executions. One runner process owns a shared
immutable source snapshot, bounded worker-local syntax caches, and the result
summary. Each fixture gets a fresh compiler session and proof state, so an
intentionally invalid program cannot prevent another fixture from compiling.
Use `--suite 17_state_proofs/caller_diagnostics` or `--test ID` to narrow the
selection. The runner reports semantic time and must report zero native builds
and zero child runs for this lane.

This complements `#["test"]` class and function harnesses: real runtime tests
can share the same executable and proven-preserved harness instance, whereas a
compiler rejection witness is data supplied to the compiler, never ill-formed
code linked into the executable. Actual archive/CBI and external process
integration tests remain independent because they need emitted native artifacts.

Example catalog entries:

```toml
[valid_array]
source = "valid_array.cb"
basis = "implementation"
state-proofs = true
check = true

[bad_access]
source = "bad_access.cb"
basis = "implementation"
state-proofs = true
reject = { code = "CAT1010", message = "memory access", line = 8 }
```

`reject` can also require `contains` or forbid `excludes` diagnostic notes/help,
and accept an explicit list of valid path-specific diagnostics. Line numbers
are one-based source lines; the primary error must correspond to the fixture.
The legacy Python runner supports the same catalog for compatibility, but the
native proof-regression command avoids launching a compiler subprocess per case.

## Isolated compiler regression tests


Install Python 3.11 or newer, build the compiler, and run from the repository root:

```powershell
python tests/run.py --compiler crucible.exe -j 4
python tests/run.py --compiler crucible.exe -j 1
python tests/run.py --compiler path/to/Crucible.exe --test hello_world
python tests/run.py --compiler path/to/Crucible.exe --suite . --timeout 60
python -m unittest discover -s tests -p test_runner.py
```

The runner discovers `suite.toml` files recursively. Test IDs consist of the suite directory relative to `tests/`, followed by the table name. `--suite` selects an exact suite directory (`.` selects the root suite); `--test` selects an exact ID. An empty selection is an error. Each test gets a fresh temporary working directory, including when runners execute concurrently. Files are removed after the run. By default up to eight tests run concurrently. Use `--jobs N` or `-j N` to override, or `-j 1` for serial debugging. Results are printed in completion order by the coordinator, with each failure diagnostic kept together. Each worker builds its own library artifacts; high worker counts increase memory and disk usage. The timeout applies separately to compilation and execution.

```toml
[return_value]
source = "simple/return_value/main.cb"
run = { exit = 42 }

[valid]
source = "simple/valid/main.cb"
compile = true

[invalid]
source = "simple/invalid/main.cb"
reject = "CAT1000"
```

`source` is relative to the suite directory and must point to a file within it. Each test specifies exactly one outcome. `compile` requires a successful compiler exit and an executable output. `run` additionally checks the exit code (0–255) and optionally `stdout` and `stderr` as exact UTF-8 bytes, including newlines. Unspecified streams are not checked. `reject` requires a normal shell exit (0), a `Build failed` report and an error with the requested diagnostic code; a crash, malformed output, or unrelated error fails. The suite validates every manifest before running tests.

The runner creates a separate `cinnabar.yaml` in each temporary working directory and starts `COMPILER MANIFEST`. It submits `build program` for positive cases or `check program` for rejection cases, then exits the live shell. Native outputs must appear in `.build/debug/program/`. Rejections require a ready diagnostic-error status and the expected structured diagnostic code. Diagnostic code stability remains a compatibility concern.

For a faster opt-in compile path, pass `--batch` to the same runner. Ordinary
cases then invoke `COMPILER --batch build MANIFEST program` or
`COMPILER --batch check MANIFEST program` without starting an editor listener
or waiting for shell prompts. A rejected program must return diagnostic exit
code 1, match the expected diagnostic and produce no executable. Dependency or
infrastructure failures (exit code 2), cancellation and crashes never count
as successful rejection tests. Custom project-library fixtures retain the
manifest shell; runtime programs still launch in their own isolated process.
There is no retry through the shell if one-shot compilation fails.

`--library-cache` remains a separate opt-in to a private per-invocation
library artifact cache. The batch option does not change library registration,
source paths, case selection, worker count, runtime expectations or proof
drill-down. Shell integration tests continue to exercise the interactive CLI.

The cases under `simple/`, the template and import cases, and the existing hello-world case are provisional Crucible regression tests, not yet a normative Cinnabar conformance suite. The current specification leaves integer-literal type selection, executable entry-point behavior, and function-parameter scope open. Rejection codes are compatibility expectations taken from the archived compiler; the fresh compiler must adopt a stable diagnostic contract before these are portable across implementations. The hello-world case also uses C interoperability, which remains open in the specification.

### Container and discard regressions

The root CMake project continues to configure the C++ bootstrap.

Run the C++ session tests through CTest and the executable suite with:

```text
python tests/run.py --compiler <path-to-crucible>
python tests/run.py --compiler <path-to-crucible> --test stdlib_vector_lifetime
```

The runner recognizes the console diagnostics and immutable executable
generations introduced by patches 002 and 004.

The new containers use ordinary tagged result alternatives for allocation
failure and overflow. Callers must consume the result (e.g. `?? void` in a
function that returns the matching error alternatives), or explicitly discard
it. The empty string has a live zero code unit, and vector spare capacity does
not contain live elements. Pointers returned by `data`, `cstr` and `at` are
non-owning and can be invalidated by storage growth.

**Bootstrap scope:** this is not full reference/lifetime conformance yet.
In particular, function parameter packs are open in the normative specification,
so `emplace_back` currently default-constructs and returns a mutable reference.
`push_back` accepts an owning value and move-constructs directly. General
variadic emplacement and constructors which raise failures are not supplied
by these patches. The string uses default construction followed by fallible
`assign`/`append` (or `clone`/`concat`), rather than the previous fallible
constructors. Named `at` replaces reliance on the bootstrap's unimplemented
overloaded subscript lowering. There is no implicit shallow copy operation.
Allocator alignment still follows the underlying C allocator and supported
host ABI; explicitly over-aligned types are outside the bootstrap subset.

### Mutability and result dispatch (008)

The bootstrap now distinguishes ordinary immutable and mutable references from
raw pointers in its semantic IR. `auto this` and independently deduced reference
parameters specialize on the call's requested access; dependent qualifiers are
substituted before checking the body. `at` returns a borrowed reference or an
ordinary `out_of_range` alternative; overloaded subscripting instead raises
`out_of_range`. A raised call transports its normal result separately from its
failure alternatives, and compound dispatch handles those failures only.

The new cases cover independent and dependent qualifiers, immutable writes and
upgrades, default instantiation and coverage, normal/raised returns, container
reference aliasing and checked subscripting, and the parenthesized abbreviated
dispatch syntax introduced by the normative specification.

Bootstrap restrictions remain: marked ordinary arguments and overloaded
subscript receivers currently require named local designations. Pointer
qualification and general reference escape/lifetime checking are incomplete.
Dispatch supports direct return, raise and valueless yield branches, not general
branch blocks or value-yield merges. Constructor failure cleanup and inferred
effective failure sets are not implemented here; raised failures propagate
through explicitly declared ordinary function failure sets.

### Standard library formatting (009)

`std::to_string` accepts typed integer values, booleans, and addressable objects
with a suitable immutable `to_string()` member returning `std::string` plus the
allocation/overflow alternatives. The generic adapter borrows its argument.
`usize::to_string` remains available. The decimal formatter handles zero and
signed minima without signed overflow; it extracts digits with native-width
long division without runtime 128-bit division. Strings are quoted and escape
quotes, backslashes, NUL, backspace, tab, newline, form feed, and carriage
return. Vectors delimit
their elements with comma-space and recursively invoke the same formatter,
including for nested vectors. Allocation failures propagate through the result.

The suite covers mixed integer widths, boundary values, empty containers,
escaping, composition, and calls with more than two arguments. This is a
printable representation, not a JSON serializer. Floating-point formatting
and wide-to-narrow string conversion remain
unsupported in this bootstrap. Numeric literals with multiple viable overloads
require an explicit conversion or a typed variable.

### Inline operation concepts and discarded results

The borrowed generic formatter requires an accessible member with a non-mutable
receiver, no ordinary parameters, and the specified string/error return form.
Inline function concepts support multiple type-parameter-qualified requirements.
Checking uses substituted parameter and return types and never requests a
witness body. Unsatisfied candidates are removed before overload selection;
rejection diagnostics identify the required operation at the call site.
Static requirements can use the bootstrap's visible qualified static
functions, but instance requirements cannot. Named/composed concepts,
concepts on classes/aliases, and generic/constrained member witnesses are not
implemented by this bootstrap update.

Tests in `concepts/` exercise successful formatting, mutable and deduced
receivers, private/deleted/ambiguous witnesses, static operations, definition
scope, mismatched parameter and result types, and fallback to another overload.
Rejection cases can require a diagnostic message substring using
`reject = { code = "CAT1006", message = "..." }`.

The `discard_result_active_payload` case discards void, different owning class
alternatives, and standard library result unions. Its output requires exactly
the active payload's destructor to run and execution to continue afterward.
