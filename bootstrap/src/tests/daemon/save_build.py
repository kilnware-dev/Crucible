"""Actual LSP workspace startup/save builds, overlay isolation, and launch-only RPC."""
import os
import pathlib
import queue
import re
import subprocess
import time


def source(value):
    # This fixture measures publication and editor isolation, not generic
    # format-string verification. Use a constant C string with the exact
    # same observable output for every source revision.
    return ('include <clib>; import <clib>;\n'
            'fn main(i32 argc, char** argv) -> i32 {\n'
            f'    clib::puts("Value: {value}");\n'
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

    def expected_value(value):
        # The native C text stream on Windows produces CRLF.
        ending = "\r\n" if os.name == "nt" else "\n"
        return (f"Value: {value}" + ending).encode()

    def assert_value(artifact, value, working=root):
        actual = subprocess.run([str(artifact)], cwd=working, capture_output=True, timeout=10)
        assert actual.returncode == 0 and actual.stdout == expected_value(value), actual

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

    def acquire(request_id, fresh=False):
        start = time.monotonic()
        send("cinnabar/launchArtifact", {"currentSource": True} if fresh else {}, request_id)
        result = response(request_id)
        assert result["success"] and result["runnable"] and result["launchLease"], result
        if fresh: assert result["currentSource"], result
        assert "awaitedBuild" in result and result["buildRevision"], result
        path = pathlib.Path(result["executable"])
        assert path == output("ttt_leaf"), result
        assert path.is_file()
        return result, (time.monotonic() - start) * 1000

    release_id = 10000
    def release(result):
        nonlocal release_id
        release_id += 1
        send("cinnabar/releaseLaunch", {"lease": result["launchLease"]}, release_id)
        assert response(release_id)["released"], result

    def launch(request_id, value, fresh=False):
        result, rpc_ms = acquire(request_id, fresh)
        generation = pathlib.Path(result["executable"])
        assert_value(generation, value, result["workingDirectory"])
        release(result)
        return generation, rpc_ms

    # Reconfigure without ever requesting Build or Save. Both newly
    # discovered usable targets, including the unselected one, must publish.
    started = time.monotonic()
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
    # The preceding configuration regression intentionally switched to
    # release/windows. This fixture's output helper expects debug/host.
    send("cinnabar/configure", {"target": "ttt_leaf", "profile": "debug", "platform": "host"}, 201)
    configured = response(201)
    assert configured["target"] == "ttt_leaf" and configured["profile"] == "debug" and configured["platform"] == "host", configured
    artifact, other_artifact = output("ttt_leaf"), output("ttt_other")
    wait_value(artifact, 42)
    wait_value(other_artifact, 70)
    startup = (time.monotonic() - started) * 1000
    opened(leaf, source(42))
    opened(other, source(70))
    first_generation, first_launch = launch(203, 42, fresh=True)
    assert first_generation == artifact
    original, other_original = snapshot(artifact), snapshot(other_artifact)
    before, other_before = requests("ttt_leaf"), requests("ttt_other")
    assert before == 1 and other_before == 1, (before, other_before)

    # Typing in the active target neither compiles it nor changes Run.
    edit(leaf, 2, source(43))
    time.sleep(.5)
    assert requests("ttt_leaf") == before
    assert launch(204, 42)[0] == first_generation
    send("cinnabar/launchArtifact", {"currentSource": True}, 2041)
    unsaved = response(2041)
    assert not unsaved["success"] and not unsaved["launchLease"] and not unsaved["executable"], unsaved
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
    # A delayed launch protects the canonical executable. Compilation may
    # finish while busy, but publication waits for the lease to release.
    delayed, _ = acquire(205)
    assert pathlib.Path(delayed["executable"]) == first_generation

    # Saving the selected target likewise ignores unsaved edits elsewhere.
    other_saved = snapshot(other_artifact)
    edit(other, 3, source(72))
    start = time.monotonic()
    leaf.write_text(source(43))
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    console_line(lambda line: "[ttt_leaf] Build compiled; publication pending" in line)
    assert requests("ttt_leaf") == before + 1
    assert_value(artifact, 42, delayed["workingDirectory"])
    release(delayed)
    saved = save_result("ttt_leaf")
    incremental = (time.monotonic() - start) * 1000
    assert saved["success"] and pathlib.Path(saved["executable"]) == artifact, saved
    current, changed_launch = launch(206, 43)
    prepared = requests("ttt_leaf")
    assert prepared == before + 1 and current == artifact, (before, prepared)
    assert_value(current, 43)
    assert_value(artifact, 43)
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
    raced = response(219)
    if raced["success"]:
        # Either it resolved before the later save, in which case it must
        # stay the exact 44 image, or the later save superseded its wait.
        actual = subprocess.run([raced["executable"]], cwd=raced["workingDirectory"],
                                capture_output=True, timeout=10)
        # Disk notifications may coalesce before their bytes are captured;
        # either newly saved value is valid, never the older 43 image.
        assert actual.returncode == 0 and actual.stdout in (expected_value(44), expected_value(45)), actual
        release(raced)
    else:
        assert not raced["executable"] and not raced["launchLease"], raced
    wait_value(artifact, 45)
    # Allow coalesced notifications and exact publication checks to settle.
    time.sleep(.25)
    assert snapshot(other_artifact) == other_saved
    prepared = requests("ttt_leaf")
    accepted = snapshot(artifact)
    latest_generation, _ = launch(207, 45)
    assert latest_generation == current == artifact
    generation_names = set(artifact.parent.glob(".crucible-exe-*"))
    assert not generation_names

    # Unchanged saves reuse the public product, even with other edits.
    for _ in range(3):
        send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    repeat = save_result("ttt_leaf")
    assert repeat["success"] and requests("ttt_leaf") == prepared, repeat
    assert snapshot(artifact) == accepted
    assert launch(220, 45)[0] == latest_generation
    assert set(artifact.parent.glob(".crucible-exe-*")) == generation_names, "unchanged save created another image"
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
    send("cinnabar/launchArtifact", {}, 208)
    failed = response(208)
    assert not failed["success"] and not failed["executable"] and not failed["launchLease"], failed
    assert snapshot(artifact) == accepted
    assert requests("ttt_leaf") == prepared

    # Run after the save notification waits for the automatic build, never
    # submits a second artifact request. It must not launch the stale 45.
    edit(leaf, 6, source(46))
    leaf.write_text(source(46))
    send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
    artifact_path, pending_ms = launch(212, 46)
    assert artifact_path == artifact == latest_generation
    prepared += 1
    assert requests("ttt_leaf") == prepared
    assert launch(213, 46)[0] == artifact_path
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
    send("cinnabar/launchArtifact", {}, 215)
    failed = response(215)
    assert not failed["success"] and not failed["executable"] and not failed["launchLease"], failed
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
    explicit_generation, _ = launch(210, 47)
    assert explicit_generation == artifact_path == artifact
    assert requests("ttt_leaf") == prepared + 1
    assert snapshot(other_artifact) == other_saved and requests("ttt_other") == other_before + 1

    # A filesystem watcher observes the actual on-disk contents too; it
    # never substitutes the still-unsaved 73 in the other editor buffer.
    other.write_text(source(74))
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": other.as_uri(), "type": 2}]})
    wait_value(other_artifact, 74)
    assert requests("ttt_other") == other_before + 2
    assert launch(211, 47)[0] == explicit_generation

    if os.name == "nt":
        # A previous application may have opened the canonical executable
        # directly and denied replacement. Publication must fail while it
        # is locked, preserve old bytes, and never fall back to another path.
        import ctypes
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
            wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        kernel.CreateFileW.restype = wintypes.HANDLE
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        old_canonical = snapshot(artifact)
        handle = kernel.CreateFileW(str(artifact), 0x80000000, 1, None, 3, 0x80, None)
        assert handle not in (None, ctypes.c_void_p(-1).value)
        try:
            edit(leaf, 9, source(48))
            leaf.write_text(source(48))
            send("textDocument/didSave", {"textDocument": {"uri": leaf.as_uri()}})
            console_line(lambda line: "[ttt_leaf] Build compiled; publication pending" in line)
            assert snapshot(artifact) == old_canonical
            compiled = requests("ttt_leaf")
        finally:
            kernel.CloseHandle(handle)
        saved = save_result("ttt_leaf")
        assert saved["success"] and pathlib.Path(saved["executable"]) == artifact, saved
        assert launch(221, 48)[0] == artifact
        assert requests("ttt_leaf") == compiled
        assert not list(artifact.parent.glob(".crucible-exe-*"))

    print(f"TTT native workspace: startup {startup:.2f} ms, selected save {incremental:.2f} ms; "
          f"launch existing {first_launch:.2f}/{changed_launch:.2f} ms; "
          "unselected save, isolated overlays, rapid saves, no native work on edit or run", flush=True)
