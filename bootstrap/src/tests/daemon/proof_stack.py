"""Proof-path exploration must not consume the native thread stack."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()

# Windows normally starts with a 1 MiB stack. Exercise the same limit on
# POSIX so the regression is reproducible without a Windows build machine.
options = {}
if sys.platform != "win32":
    import resource
    def limit_stack():
        soft, hard = resource.getrlimit(resource.RLIMIT_STACK)
        size = min(1024 * 1024, hard) if hard != resource.RLIM_INFINITY else 1024 * 1024
        resource.setrlimit(resource.RLIMIT_STACK, (size, hard))
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    options["preexec_fn"] = limit_stack

with tempfile.TemporaryDirectory(prefix="proof-stack-") as temp:
    project = pathlib.Path(temp)
    manifest = project / "cinnabar.yaml"
    manifest.write_text('version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    proofs: true\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    source = project / "main.cb"
    # Each false edge proceeds to another unknown condition, while each
    # true edge returns. The number of feasible paths is linear, but the
    # old recursive explorer exhausted a 1 MiB stack before its path budget.
    prefix = 'fn main(i32 argc, char** argv) -> i32 {\n' + ''.join(
        f'    if (argc == {i}) {{ return 0; }}\n' for i in range(256))
    for name, tail, expected in (
        ("deep_valid", "    return 0;\n}", 0),
        ("deep_invalid", "    i32* p = nullptr; return *p;\n}", 1),
    ):
        source.write_text(prefix + tail)
        result = subprocess.run([str(compiler), "--batch", "check", str(manifest), "app"],
                                cwd=project, capture_output=True, text=True, timeout=90, **options)
        output = result.stdout + result.stderr
        assert result.returncode == expected, (name, result.returncode, output)
        if expected:
            assert "CAT1010" in output and "null" in output, output
        else:
            assert "Check succeeded" in output, output
        print(name, "PASS", flush=True)
    recursive = '''fn countdown(u32 count) -> u32 {
        if (count == 0) { return 0; }
        return countdown(count - 1) + 1;
    }
    fn main(i32 argc, char** argv) -> i32 { return (i32)countdown(40) - 40; }
    '''
    for name, text, expected in (
        ("bounded_recursive_valid", recursive, 0),
        ("recursive_budget_rejection", recursive.replace("countdown(40)", "countdown(1000)"), 1),
    ):
        source.write_text(text)
        result = subprocess.run([str(compiler), "--batch", "check", str(manifest), "app"],
                                cwd=project, capture_output=True, text=True, timeout=90, **options)
        output = result.stdout + result.stderr
        assert result.returncode == expected, (name, result.returncode, output)
        if expected:
            assert "CAT1010" in output and "budget exhausted" in output, output
        else:
            assert "Check succeeded" in output, output
        print(name, "PASS", flush=True)
