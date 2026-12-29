"""Actual LSP workspace startup/save builds, overlay isolation, and launch-only RPC."""
import os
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
    other = root / "ttt_other.cb"
    leaf.write_text(source(42))
    other.write_text(source(70))
    manifest.write_text(manifest.read_text() +
                        '  ttt_leaf:\n    type: executable\n    entry: ttt_leaf.cb\n'
                        '  ttt_other:\n    type: executable\n    entry: ttt_other.cb\n')

    def console_line(predicate):
        deadline = time.monotonic() + 30
        while True:
            try:
                line = console.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty as exc:
                raise TimeoutError("waiting for save-build console evidence") from exc
            if predicate(line):
                return line

    def requests(target):
        process.stdin.write(f"stats {target}\n".encode())
        process.stdin.flush()
        line = console_line(lambda line: "artifact_requests=" in line)
        return int(re.search(r"artifact_requests=(\d+)", line).group(1))

    def edit(path, version, text):
        send("textDocument/didChange", {"textDocument": {"uri": path.as_uri(), "version": version},
             "contentChanges": [{"text": text}]})

    def output(target):
        return root / ".build" / "debug" / (target + (".exe" if os.name == "nt" else ""))

    def assert_value(artifact, value, working=root):
        actual = subprocess.run([str(artifact)], cwd=working, capture_output=True, timeout=10)
        assert actual.returncode == 0 and actual.stdout == f"Value: {value}\n".encode(), actual

    def wait_value(artifact, value):
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if artifact.is_file():
                try:
                    assert_value(artifact, value)
                    return
                except (AssertionError, OSError):
                    # An earlier disk revision may still be published while
                    # the newer one builds. Never launch through a build RPC.
                    pass
            time.sleep(.05)
        raise TimeoutError(f"waiting for {artifact.name} to publish Value: {value}")

    def snapshot(path):
        return path.read_bytes(), path.stat().st_mtime_ns

    def save_result(target):
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, f"save-build result for {target}")
            if isinstance(item, Exception):
                raise item
            if item.get("method") == "cinnabar/saveBuild" and item["params"]["target"] == target:
                return item["params"]

    def save(path, target, text):
        path.write_text(text)
        start = time.monotonic()
        send("textDocument/didSave", {"textDocument": {"uri": path.as_uri()}})
        return save_result(target), (time.monotonic() - start) * 1000

    def launch(request_id, value):
        start = time.monotonic()
        send("cinnabar/launchArtifact", {}, request_id)
        result = response(request_id)
        assert result["success"] and result["runnable"], result
        assert "awaitedBuild" in result and result["buildRevision"], result
        rpc_ms = (time.monotonic() - start) * 1000
        artifact = pathlib.Path(result["executable"])
        assert_value(artifact, value, result["workingDirectory"])
        return artifact, rpc_ms

    # Reconfigure without ever requesting Build or Save. Both newly
    # discovered usable targets, including the unselected one, must publish.
    started = time.monotonic()
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
    send("cinnabar/configure", {"target": "ttt_leaf"}, 201)
    assert response(201)["target"] == "ttt_leaf"
    artifact, other_artifact = output("ttt_leaf"), output("ttt_other")
    wait_value(artifact, 42)
    wait_value(other_artifact, 70)
    startup = (time.monotonic() - started) * 1000
    opened(leaf, source(42))
    opened(other, source(70))
    _, first_launch = launch(203, 42)
    original, other_original = snapshot(artifact), snapshot(other_artifact)
    before, other_before = requests("ttt_leaf"), requests("ttt_other")
    assert before == 1 and other_before == 1, (before, other_before)

    # Typing in the active target neither compiles it nor changes Run.
    edit(leaf, 2, source(43))
    time.sleep(.5)
    assert requests("ttt_leaf") == before
    assert launch(204, 42)[0] == artifact
    assert snapshot(artifact) == original

    # Save the unselected target despite an unrelated unsaved buffer.
    edit(other, 2, source(71))
    saved, _ = save(other, "ttt_other", source(71))
    assert saved["success"] and saved["runnable"], saved
    assert pathlib.Path(saved["executable"]) == other_artifact
    assert_value(other_artifact, 71)
    assert snapshot(other_artifact)[0] != other_original[0]
    assert requests("ttt_other") == other_before + 1
    assert requests("ttt_leaf") == before and snapshot(artifact) == original
    assert launch(205, 42)[0] == artifact

    # Saving the selected target likewise ignores unsaved edits elsewhere.
    other_saved = snapshot(other_artifact)
    edit(other, 3, source(72))
    saved, incremental = save(leaf, "ttt_leaf", source(43))
    assert saved["success"], saved
    current, changed_launch = launch(206, 43)
    prepared = requests("ttt_leaf")
    assert prepared == before + 1 and current == artifact, (before, prepared)
    assert snapshot(other_artifact) == other_saved and requests("ttt_other") == other_before + 1

    # Rapid saves supersede an earlier revision; the latest disk bytes must
    # publish even when another document is edited in the same burst.
    edit(leaf, 3, source(44))
    leaf.write_text(source(44))
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    edit(other, 4, source(73))
    edit(leaf, 4, source(45))
    leaf.write_text(source(45))
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    latest = save_result("ttt_leaf")
    assert latest["success"], latest
    wait_value(artifact, 45)
    # Allow coalesced notifications and exact publication checks to settle.
    time.sleep(.25)
    assert snapshot(other_artifact) == other_saved
    prepared = requests("ttt_leaf")
    accepted = snapshot(artifact)
    assert launch(207, 45)[0] == artifact

    # Unchanged saves reuse the public product, even with other edits.
    for _ in range(3):
        send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    repeat = save_result("ttt_leaf")
    assert repeat["success"] and requests("ttt_leaf") == prepared, repeat
    assert snapshot(artifact) == accepted
    # Drain duplicate unchanged-save acknowledgements, if any, before
    # checking the next changed save.
    time.sleep(.3)
    while True:
        try:
            item = next_message(time.monotonic() + .05, "settled save notifications")
            if isinstance(item, Exception):
                raise item
            if item.get("method") == "cinnabar/saveBuild":
                assert item["params"]["success"], item
        except TimeoutError:
            break

    invalid = "fn main() -> i32 { return +; }"
    edit(leaf, 5, invalid)
    rejected, _ = save(leaf, "ttt_leaf", invalid)
    assert not rejected["success"] and not rejected["executable"] and not rejected["deferred"], rejected
    assert launch(208, 45)[0] == artifact
    assert snapshot(artifact) == accepted
    assert requests("ttt_leaf") == prepared

    # Run after the save notification waits for the automatic build, never
    # submits a second artifact request. It must not launch the stale 45.
    edit(leaf, 6, source(46))
    leaf.write_text(source(46))
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    artifact_path, pending_ms = launch(212, 46)
    assert artifact_path == artifact
    prepared += 1
    assert requests("ttt_leaf") == prepared
    assert launch(213, 46)[0] == artifact
    print(f"Automatic save followed by Run: {pending_ms:.2f} ms; no duplicate artifact request", flush=True)

    # Capture an in-flight failing saved revision without falling back to
    # the previous executable. A larger parser workload ensures the request
    # reaches the server while that saved pass is active.
    broken = source(47) + "".join(f"fn pending_{i}() -> i32 {{ return {i}; }}\n" for i in range(1200)) + invalid
    # Avoid a duplicate main diagnostic obscuring the actual syntax error.
    broken = broken.replace(invalid, "fn invalid_result() -> i32 { return +; }")
    edit(leaf, 7, broken)
    leaf.write_text(broken)
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    send("cinnabar/launchArtifact", {"target": "ttt_leaf"}, 214)
    rejected_launch = response(214)
    assert rejected_launch["awaitedBuild"] and not rejected_launch["success"] and not rejected_launch["executable"], rejected_launch
    assert launch(215, 46)[0] == artifact
    assert requests("ttt_leaf") == prepared

    # A caller holding an obsolete acknowledged target must not launch.
    send("cinnabar/launchArtifact", {"target": "ttt_other"}, 216)
    mismatch = response(216)
    assert not mismatch["success"] and not mismatch["executable"], mismatch

    # Explicit Build still uses the requested unsaved editing snapshot.
    # It must not compile an independent target's unsaved overlay.
    edit(leaf, 8, source(47))
    send("cinnabar/build", {}, 209)
    explicit = response(209)
    assert explicit["success"] and explicit["runnable"], explicit
    assert launch(210, 47)[0] == artifact
    assert requests("ttt_leaf") == prepared + 1
    assert snapshot(other_artifact) == other_saved and requests("ttt_other") == other_before + 1

    # A filesystem watcher observes the actual on-disk contents too; it
    # never substitutes the still-unsaved 73 in the other editor buffer.
    other.write_text(source(74))
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": other.as_uri(), "type": 2}]})
    wait_value(other_artifact, 74)
    assert requests("ttt_other") == other_before + 2
    assert launch(211, 47)[0] == artifact

    print(f"TTT native workspace: startup {startup:.2f} ms, selected save {incremental:.2f} ms; "
          f"launch existing {first_launch:.2f}/{changed_launch:.2f} ms; "
          "unselected save, isolated overlays, rapid saves, no native work on edit or run", flush=True)
