#!/usr/bin/env python3
"""Measure resident Crucible save-to-native-artifact and run latency."""

import argparse
import json
from pathlib import Path
import re
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from shell_runner import Shell


class FastShell(Shell):
    """Use a shorter polling interval than ordinary integration tests."""

    def wait_for(self, condition, start=0, deadline=None):
        if deadline is None:
            deadline = time.monotonic() + self.timeout
        while True:
            data = self.output()[start:]
            if condition(data):
                return data
            if self.process.poll() is not None:
                raise self.failure("shell exited before expected output")
            if time.monotonic() >= deadline:
                raise self.failure("timed out waiting for expected output")
            time.sleep(0.002)


def balanced(expressions):
    if len(expressions) == 1:
        return expressions[0]
    midpoint = len(expressions) // 2
    return f"({balanced(expressions[:midpoint])} + {balanced(expressions[midpoint:])})"


def group_source(group, indices, special=None, meta_inline=False):
    lines = []
    for index in indices:
        body = f"return x + {index % 11};"
        if index == 0 and special is not None:
            body = special
        prefix = "meta inline " if index == 0 and meta_inline else ""
        lines.append(f"{prefix}fn f{index:05d}(i32 x) -> i32 {{ {body} }}")
    calls = balanced([f"f{index:05d}(x)" for index in indices])
    lines.append(f"export fn sum{group:04d}(i32 x) -> i32 {{ return {calls}; }}")
    return "\n".join(lines) + "\n"


def generate_fixture(destination, args):
    groups = [
        list(range(i, min(i + 32, args.functions)))
        for i in range(0, args.functions, 32)
    ]
    for group, indices in enumerate(groups):
        (destination / f"g{group:04d}.cb").write_text(
            group_source(group, indices, meta_inline=args.meta_inline), encoding="utf-8"
        )
    imports = "\n".join(
        f'include "g{group:04d}.cb";\nimport "g{group:04d}.cb";'
        for group in range(len(groups))
    )
    calls = balanced([f"sum{group:04d}(argc)" for group in range(len(groups))])
    main = f"{imports}\nfn main(i32 argc, char** argv) -> i32 {{ return ({calls}) % 100; }}\n"
    (destination / "main.cb").write_text(main, encoding="utf-8")
    manifest = destination / "cinnabar.yaml"
    manifest.write_text(
        f'''version: "2026.12"
default_target: app
profiles:
  debug:
    optimization: {args.optimization}
    debug: false
    tests: false
targets:
  app:
    type: executable
    entry: main.cb
''',
        encoding="utf-8",
    )
    return groups, manifest


def successful_build(data):
    return b"[app] Build succeeded" in data or b"[app] Build failed" in data


def verify_run(shell, expected):
    started = time.monotonic()
    output = shell.command("run --inline app")
    match = re.search(rb"Process exited with code (\d+)", output)
    if not match or int(match.group(1)) != expected:
        raise AssertionError((expected, output))
    return round((time.monotonic() - started) * 1000, 3)


def record(results, shell, name, elapsed, expected):
    stats = shell.command("stats app").decode(errors="replace")
    result = {
        "case": name,
        "save_to_artifact_ms": round(elapsed * 1000, 3),
        "run_command_ms": verify_run(shell, expected),
        "exit": expected,
        "stats": stats,
    }
    results.append(result)
    print(json.dumps({key: value for key, value in result.items() if key != "stats"}), flush=True)


def run(args):
    compiler = Path(args.compiler).resolve()
    parent = Path(args.output_dir).resolve() if args.output_dir else Path(tempfile.gettempdir())
    parent.mkdir(parents=True, exist_ok=True)
    destination = Path(
        tempfile.mkdtemp(prefix=f"crucible-ttt-{args.functions}-{args.optimization}-", dir=parent)
    )
    print(f"fixture {destination}", flush=True)
    groups, manifest = generate_fixture(destination, args)
    command = [str(compiler), "--plain", "--no-lsp"]
    if args.incremental_native:
        command.append("--incremental-native")
    command.append(str(manifest))
    results = []
    baseline = (args.functions + sum(index % 11 for index in range(args.functions))) % 100
    started = time.monotonic()
    with FastShell(command, cwd=destination, timeout=args.timeout) as shell:
        startup = shell.wait_for(successful_build)
        assert b"[app] Build succeeded" in startup, startup
        record(results, shell, "cold-open", time.monotonic() - started, baseline)
        for _ in range(3):
            started = time.monotonic()
            output = shell.complete("build", "app")
            assert b"Build succeeded" in output, output
            record(results, shell, "warm-no-change", time.monotonic() - started, baseline)
        cases = (
            ("same-length-literal", "return x + 1;", 1),
            ("local-expression", "return (x + 1) + 1;", 2),
            ("local-control-flow", "if (x == 1) { return x + 3; } return x + 2;", 3),
            ("restore-original", None, 0),
        )
        for name, body, delta in cases:
            previous = len(shell.output())
            started = time.monotonic()
            (destination / "g0000.cb").write_text(
                group_source(0, groups[0], body, meta_inline=args.meta_inline), encoding="utf-8"
            )
            output = shell.wait_for(successful_build, start=previous)
            assert b"[app] Build succeeded" in output, output
            record(results, shell, name, time.monotonic() - started, (baseline + delta) % 100)
        assert shell.finish().returncode == 0
    report = {
        "compiler": str(compiler),
        "functions": args.functions,
        "optimization": args.optimization,
        "incremental_native": args.incremental_native,
        "meta_inline": args.meta_inline,
        "fixture": str(destination),
        "results": results,
    }
    path = destination / "report.json"
    path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler")
    parser.add_argument("--functions", type=int, default=128)
    parser.add_argument("--optimization", default="O2", choices=("O0", "O2"))
    parser.add_argument("--incremental-native", action="store_true")
    parser.add_argument("--meta-inline", action="store_true")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--output-dir", help="Parent directory for the generated fixture and report")
    args = parser.parse_args()
    if not 1 <= args.functions <= 10000:
        parser.error("--functions must be between 1 and 10000")
    print("report", run(args), flush=True)


if __name__ == "__main__":
    main()
