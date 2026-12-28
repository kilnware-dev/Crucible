"""Focused native editor private-build/F5 witness, using the live LSP harness."""
import pathlib
import queue
import re
import subprocess
import time


def source(value):
    return ('include <std>; import <std>;\n'
            'fn main(i32 argc, char** argv) -> i32 {\n'
            f'    i32 value = {value};\n'
            '    discard std::println(std::out, f"Value: {value}");\n'
            '    return 0;\n'
            '}\n')


def verify_speculation(root, manifest, process, console, send, response, opened):
    # This fixture has no local native dependency; the linked and stale
    # dependency cases are exercised by the surrounding full LSP suite.
    leaf = root / "ttt_leaf.cb"
    leaf.write_text(source(42))
    manifest.write_text(manifest.read_text() +
                        '  ttt_leaf:\n    type: executable\n    entry: ttt_leaf.cb\n')
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
    send("cinnabar/configure", {"target": "ttt_leaf"}, 201)
    assert response(201)["target"] == "ttt_leaf"
    opened(leaf, source(42))

    def console_line(predicate):
        deadline = time.monotonic() + 30
        while True:
            try:
                line = console.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty as exc:
                raise TimeoutError("waiting for private-build console evidence") from exc
            if predicate(line):
                return line

    def requests():
        process.stdin.write(b"stats ttt_leaf\n")
        process.stdin.flush()
        line = console_line(lambda line: "artifact_requests=" in line)
        return int(re.search(r"artifact_requests=(\d+)", line).group(1))

    def build_and_run(request_id, value):
        start = time.monotonic()
        send("cinnabar/build", {}, request_id)
        result = response(request_id)
        assert result["success"] and result["runnable"], result
        rpc_ms = (time.monotonic() - start) * 1000
        artifact = pathlib.Path(result["executable"])
        actual = subprocess.run([str(artifact)], cwd=result["workingDirectory"],
                                capture_output=True, timeout=10)
        assert actual.returncode == 0 and actual.stdout == f"Value: {value}\n".encode(), actual
        return artifact, rpc_ms, (time.monotonic() - start) * 1000

    # Immediate explicit request covers the cold/miss or in-flight path.
    artifact, cold_rpc, cold_total = build_and_run(202, 42)
    original = (artifact.read_bytes(), artifact.stat().st_mtime_ns)
    before = requests()
    send("textDocument/didChange", {"textDocument": {"uri": leaf.as_uri(), "version": 2},
         "contentChanges": [{"text": source(43)}]})
    console_line(lambda line: "[ttt_leaf] Private build ready" in line)
    prepared = requests()
    assert prepared == before + 1, (before, prepared)
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == original
    current, warm_rpc, warm_total = build_and_run(203, 43)
    assert current == artifact and requests() == prepared
    assert artifact.read_bytes() != original[0]
    accepted = (artifact.read_bytes(), artifact.stat().st_mtime_ns)

    send("textDocument/didChange", {"textDocument": {"uri": leaf.as_uri(), "version": 3},
         "contentChanges": [{"text": "fn main() -> i32 { return +; }"}]})
    send("cinnabar/build", {}, 204)
    rejected = response(204)
    assert not rejected["success"] and not rejected["executable"], rejected
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == accepted
    assert requests() == prepared
    print(f"TTT native RPC-to-app-marker/exit: first {cold_rpc:.2f}/{cold_total:.2f} ms, "
          f"ready private {warm_rpc:.2f}/{warm_total:.2f} ms; exact emission reuse verified", flush=True)
