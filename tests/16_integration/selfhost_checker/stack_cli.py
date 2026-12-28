"""Prove native stack resource errors, including the default Windows stack."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()

# Linux constrains the actual child stack to 1 MiB, rather than relying on
# the host's usually much larger default. Windows runs with PE stack reserve.
options = {}
if os.name == "posix":
    import resource

    def constrain_stack():
        _, hard = resource.getrlimit(resource.RLIMIT_STACK)
        limit = 1024 * 1024
        if hard != resource.RLIM_INFINITY:
            limit = min(limit, hard)
        resource.setrlimit(resource.RLIMIT_STACK, (limit, hard))

    options["preexec_fn"] = constrain_stack

lead = "fn main(i32 argc, char** argv) -> i32 { "
parser_reason = b"native parser nesting limit exceeded\n"
checker_reason = b"semantic nesting beyond the checker limit\n"

with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)

    def verify(label, body, expected, helper=""):
        (root / "depth.cb").write_text(lead + body + " } " + helper, encoding="utf-8")
        result = subprocess.run([compiler, "--check", "depth.cb"], cwd=root,
                                capture_output=True, timeout=30, **options)
        assert result.returncode == expected and not result.stdout, (label, result)
        if expected == 0:
            assert not result.stderr, (label, result)
        elif expected == 2:
            assert b": resource limit " in result.stderr and result.stderr.endswith(parser_reason), (label, result)
        elif expected == 3:
            assert b": unsupported semantics " in result.stderr and result.stderr.endswith(checker_reason), (label, result)

    helper = "fn helper(i32 n) -> i32 { return n; }"
    for count, expected in ((120, 0), (125, 2), (200, 2)):
        verify("groups", "return " + "(" * count + "argc" + ")" * count + ";", expected)
        verify("calls", "return " + "helper(" * count + "argc" + ")" * count + ";", expected, helper)
        verify("prefix", "return " + "+ " * count + "argc;", expected)
    for count, expected in ((125, 0), (200, 3)):
        verify("left-deep", "return argc" + " + 1" * count + ";", expected)
    for count, expected in ((50, 0), (120, 3), (125, 2), (200, 2)):
        verify("right-deep", "return " + "argc + (" * count + "argc" + ")" * count + ";", expected)
    for count, expected in ((50, 0), (100, 2), (200, 2)):
        verify("nested-blocks", "{" * count + "return argc;" + "}" * count, expected)

print("PASS native bounded parser/checker stack (groups, calls, prefix, left/right chains, blocks)")
