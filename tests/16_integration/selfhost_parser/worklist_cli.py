"""Prove bounded expression parsing independently of semantic recursion."""
from pathlib import Path
import argparse
import os
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("arena", type=Path)
parser.add_argument("--baseline", type=Path,
                    help="optional original parser arena executable, normal stack")
parser.add_argument("--stack-kib", type=int, default=512)
args = parser.parse_args()
arena = args.arena.resolve()
options = {}
if os.name == "posix":
    import resource

    def constrain_stack():
        _, hard = resource.getrlimit(resource.RLIMIT_STACK)
        limit = args.stack_kib * 1024
        if hard != resource.RLIM_INFINITY:
            limit = min(limit, hard)
        resource.setrlimit(resource.RLIMIT_STACK, (limit, hard))

    options["preexec_fn"] = constrain_stack

cases = [
    ("1 + 2 * 3 - 4", 0), ("a = b = 1 + 2 * 3", 0),
    ("a || b && c | d ^ e & f", 0), ("a < b == c > d", 0),
    ("a + (b * (c - d))", 0), ("helper(a + b, c * d) + other()[a + b]", 0),
    ("@obj.method(a + b)[i].field++", 0), ("+ - !x", 0),
    ("a + b + c * d / e % f", 0),
    ("a == b != c", 1), ("a < b < c", 1), ("a +", 1), ("a + (b", 1),
    ("a ?? b", 3), ("a ? b : c", 3),
    ("argc" + " + 1" * 250, 0),
]
# Each grammar pathway exercises the original syntax depth rather than
# merely counting parentheses. The parser's limit is reached independently
# of the semantic checker's depth policy.
for count, expected in ((120, 0), (200, 2)):
    cases += [
        ("(" * count + "argc" + ")" * count, expected),
        ("argc + (" * count + "argc" + ")" * count, expected),
        ("helper(" * count + "argc" + ")" * count, expected),
        ("+ " * count + "argc", expected),
        ("argc = " * count + "argc", expected),
        ("a[" * count + "argc" + "]" * count, expected),
    ]

total = 0
for expression, expected in cases:
    source = f"fn f() {{ discard {expression}; }}"
    current = subprocess.run([arena, source], capture_output=True, timeout=30, **options)
    assert (current.returncode, current.stderr) == (expected, b""), (expression, current)
    if expected == 0:
        rows = current.stdout.splitlines()
        count, root = map(int, rows[0].split())
        assert len(rows) == count + 1 and 1 <= root <= count
        for row in rows[1:]:
            kind, begin, end, payload, exported, first, last, sibling = map(int, row.split())
            assert begin <= end and exported in (0, 1)
            assert all(0 <= link <= count for link in (first, last, sibling))
        total += count
    else:
        assert not current.stdout, (expression, current)
    if args.baseline:
        previous = subprocess.run([args.baseline.resolve(), source], capture_output=True, timeout=30)
        assert (previous.returncode, previous.stdout, previous.stderr) == (
            current.returncode, current.stdout, current.stderr
        ), (expression, previous, current)

print(f"PASS expression worklist: {len(cases)} cases, {total} arena nodes"
      + (" with exact before/after arena parity" if args.baseline else ""))
