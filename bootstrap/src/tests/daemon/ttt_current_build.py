"""Measure the current-build RPC used by VSIX Run/F5, followed by native launch."""
import pathlib
import queue
import subprocess
import threading
import time


def verify_current_build(root, manifest, send, response, opened, next_message, source):
    entry = root / "ttt_current.cb"
    entry.write_text(source(71))
    manifest.write_text(manifest.read_text() +
                        '  ttt_current:\n    type: executable\n    entry: ttt_current.cb\n')
    send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
    send("cinnabar/configure", {"target": "ttt_current"}, 210)
    assert response(210)["target"] == "ttt_current"
    opened(entry, source(71))

    def build_and_launch(request_id, value, label):
        start = time.monotonic()
        send("cinnabar/build", {}, request_id)
        result = response(request_id)
        rpc_at = time.monotonic()
        assert result["success"] and result["runnable"], result
        timings = result["buildTimings"]
        assert timings["continuationUs"] >= timings["requestUs"] >= 0, timings
        assert timings["manifestChecks"] > 0, timings
        artifact = pathlib.Path(result["executable"])
        # Capture the earliest observed stdout marker, separately from
        # response and exit, to avoid disguising spawn/exit cost as RPC cost.
        received = queue.Queue()
        with subprocess.Popen([str(artifact)], cwd=result["workingDirectory"],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as app:
            def reader():
                line = app.stdout.readline()
                received.put((time.monotonic(), line))
            thread = threading.Thread(target=reader, daemon=True)
            thread.start()
            try:
                marker_at, line = received.get(timeout=10)
                assert line == f"Value: {value}\n".encode(), line
                assert app.wait(timeout=10) == 0
                exited_at = time.monotonic()
                assert app.stdout.read() == b"" and app.stderr.read() == b""
            finally:
                if app.poll() is None:
                    app.kill()
                app.wait(timeout=10)
                thread.join(timeout=10)
        print(f"TTT current build ({label}): RPC {(rpc_at-start)*1000:.2f} ms; "
              f"first marker {(marker_at-start)*1000:.2f} ms; exit {(exited_at-start)*1000:.2f} ms; "
              f"{timings}", flush=True)
        return artifact, timings

    def change(version, value):
        text = source(value) if isinstance(value, int) else value
        send("textDocument/didChange", {"textDocument": {"uri": entry.as_uri(), "version": version},
                                       "contentChanges": [{"text": text}]})
        return text

    def save(text):
        entry.write_text(text)
        send("textDocument/didSave", {"textDocument": {"uri": entry.as_uri()}})

    def saved_result():
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, "current-build save result")
            if isinstance(item, Exception):
                raise item
            if item.get("method") == "cinnabar/saveBuild":
                result = item["params"]
                if result["target"] == "ttt_current":
                    assert result["success"], result
                    return result

    artifact, _ = build_and_launch(211, 71, "cold")
    original = (artifact.read_bytes(), artifact.stat().st_mtime_ns)
    assert build_and_launch(212, 71, "ready")[0] == artifact
    assert (artifact.read_bytes(), artifact.stat().st_mtime_ns) == original

    save(change(2, 72))
    saved_result()
    assert build_and_launch(213, 72, "save prepared")[0] == artifact
    prepared = (artifact.read_bytes(), artifact.stat().st_mtime_ns)
    assert prepared[0] != original[0]

    # Attempt a real overlapping request after the quiet interval. Whether
    # native emission is still running varies with host speed; deterministic
    # continuation adoption is tested in the native C++ suite instead.
    save(change(3, 73))
    time.sleep(.075)
    _, timings = build_and_launch(214, 73, "concurrent save")
    print(f"TTT overlapping save actually adopted: {timings['adoptedSave']}", flush=True)

    # Deliberately tamper with the public file while no app is running.
    # A ready graph may not return that file as valid merely by revision.
    bytes73 = artifact.read_bytes()
    artifact.write_bytes(b"tampered public executable")
    assert build_and_launch(215, 73, "repair public file")[0] == artifact
    assert artifact.read_bytes() == bytes73

    change(4, "fn main() -> i32 { return +; }")
    send("cinnabar/build", {}, 216)
    rejected = response(216)
    assert not rejected["success"] and not rejected["executable"], rejected
    assert artifact.read_bytes() == bytes73

    change(5, 74)
    assert build_and_launch(217, 74, "unsaved recovery")[0] == artifact
    send("textDocument/didClose", {"textDocument": {"uri": entry.as_uri()}})
