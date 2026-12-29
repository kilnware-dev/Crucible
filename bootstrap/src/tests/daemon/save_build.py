"""Native editor save-build and launch-existing witness using actual LSP RPC."""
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


def verify_save_build(root, manifest, process, console, send, response, opened, next_message):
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
                raise TimeoutError("waiting for save-build console evidence") from exc
            if predicate(line):
                return line

    def requests():
        process.stdin.write(b"stats ttt_leaf\n")
        process.stdin.flush()
        line = console_line(lambda line: "artifact_requests=" in line)
        return int(re.search(r"artifact_requests=(\d+)", line).group(1))

    def save_result():
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, "save-build result")
            if isinstance(item, Exception):
                raise item
            if item.get("method") == "cinnabar/saveBuild":
                result = item["params"]
                assert result["target"] == "ttt_leaf", result
                return result

    def save(text):
        leaf.write_text(text)
        start = time.monotonic()
        send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
        return save_result(), (time.monotonic() - start) * 1000

    def launch(request_id, value):
        start = time.monotonic()
        send("cinnabar/launchArtifact", {}, request_id)
        result = response(request_id)
        assert result["success"] and result["runnable"], result
        rpc_ms = (time.monotonic() - start) * 1000
        artifact = pathlib.Path(result["executable"])
        actual = subprocess.run([str(artifact)], cwd=result["workingDirectory"],
                                capture_output=True, timeout=10)
        assert actual.returncode == 0 and actual.stdout == f"Value: {value}\n".encode(), actual
        return artifact, rpc_ms

    # No native work on open, idle, or launch without a prior artifact.
    time.sleep(.5)
    assert requests() == 0
    send("cinnabar/launchArtifact", {}, 202)
    missing = response(202)
    assert not missing["success"] and "Build it first" in missing["message"], missing
    assert requests() == 0

    saved, cold = save(source(42))
    assert saved["success"] and saved["runnable"], saved
    artifact, first_launch = launch(203, 42)
    original = (artifact.read_bytes(), artifact.stat().st_mtime_ns)
    before = requests()
    assert before == 1, before

    # Typing does not build; launchArtifact explicitly runs the last publication.
    send("textDocument/didChange", {"textDocument": {"uri": leaf.as_uri(), "version": 2},
         "contentChanges": [{"text": source(43)}]})
    time.sleep(.5)
    assert requests() == before
    assert launch(204, 42)[0] == artifact
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == original

    saved, incremental = save(source(43))
    assert saved["success"], saved
    current, changed_launch = launch(205, 43)
    prepared = requests()
    assert prepared == before + 1 and current == artifact, (before, prepared)
    accepted = (artifact.read_bytes(), artifact.stat().st_mtime_ns)
    assert accepted[0] != original[0]

    # Repeated unchanged saves coalesce and reuse the exact published graph.
    for _ in range(3):
        send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    repeat = save_result()
    assert repeat["success"] and requests() == prepared, repeat
    assert launch(206, 43)[0] == artifact
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == accepted

    invalid = "fn main() -> i32 { return +; }"
    send("textDocument/didChange", {"textDocument": {"uri": leaf.as_uri(), "version": 3},
         "contentChanges": [{"text": invalid}]})
    rejected, _ = save(invalid)
    assert not rejected["success"] and not rejected["executable"], rejected
    assert launch(207, 43)[0] == artifact
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == accepted
    assert requests() == prepared

    # Explicit Build remains available and intentionally builds the current
    # editing snapshot, even if it has not yet been saved.
    send("textDocument/didChange", {"textDocument": {"uri": leaf.as_uri(), "version": 4},
         "contentChanges": [{"text": source(44)}]})
    send("cinnabar/build", {}, 208)
    explicit = response(208)
    assert explicit["success"] and explicit["runnable"], explicit
    assert launch(209, 44)[0] == artifact
    assert requests() == prepared + 1

    print(f"TTT native save-build: cold {cold:.2f} ms, incremental {incremental:.2f} ms; "
          f"launch existing {first_launch:.2f}/{changed_launch:.2f} ms; no native work on edit or run", flush=True)

    # The actual VSIX F5/Run command uses cinnabar/build, not launchArtifact.
    send("textDocument/didClose", {"textDocument": {"uri": leaf.as_uri()}})
    from ttt_current_build import verify_current_build
    verify_current_build(root, manifest, send, response, opened, next_message, source)
