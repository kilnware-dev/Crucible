# Edit-to-run performance experiments

These are opt-in developer benchmarks, not tests run by the normal harness.
They generate isolated synthetic sources or objects and verify actual output;
no user project is edited. Use the same computer, compiler, profile and
configuration when comparing results. Report source commit, warm/cold state,
wall time and compiler phase counters. These measurements do not measure Visual
Studio debugger startup, process creation on Windows, or actual first frame.

## Resident edit loop

```
python tests/performance/benchmark_edit_loop.py /path/to/crucible --functions 10000 --optimization O2 --incremental-native --meta-inline
```

The fixture has 314 files at 10,000 functions, in groups of 32 plus a root. It
uses balanced sums to avoid making depth of an unrelated expression the
bottleneck. On saved edits it runs the executable using Crucible's resident
shell and independently checks the exit value for changes to a literal, a
local expression, and local control flow, and restoring the original source.
It records the open/save-to-artifact wall time, run-command wall time, and
phase counters. `--meta-inline` makes one changed leaf a forced-inline
function; use on B4 or newer. `--optimization O0` is useful for developer
latency. `--output-dir` lets you retain fixture and report in a chosen directory.

## Native link scaling

```
python tests/performance/benchmark_coff_link.py --lld-link /path/to/lld-link --llvm-ar /path/to/llvm-ar
```

The benchmark emits synthetic x86-64 PE/COFF objects in groups of 128, 1,000,
and 10,000 functions. Each has 128 bytes of code and a relative call to its
successor. It compares loose objects versus indexed COFF archive inputs and
one versus eight linker threads, measuring warm medians over five runs. It
then changes a single member, measures archive-update and full relink latency,
and validates the edited immediate, every relocated call and every function
slot in the final PE without running the PE. It does **not** include real debug
information, exception unwinding, the standard library, or Windows filesystem
latency. A synthetic linker benchmark should guide decisions, not substitute
for real application measurements.
