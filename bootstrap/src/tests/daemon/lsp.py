"""LSP smoke test; run with a built Crucible executable as the sole argument."""
import io
import json
import os
import socket
import time
import pathlib
import queue
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from process_runner import Process, exit_description

exe = pathlib.Path(sys.argv[1]).resolve()
editor_mode = "--editor" in sys.argv[2:]

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    main = root / "main.cb"
    api = root / "api.cb"
    manifest = root / "cinnabar.yaml"
    manifest.write_text("""version: "12-2026"
project:
  name: LSPTest
default_target: app
defaults:
  platform: host
platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
targets:
  app:
    type: executable
    entry: main.cb
  dep:
    type: static
    entry: dep/main.cb
    source-paths:
      - dep-src
  backend:
    type: shared
    entry: backend/main.cb
""")
    # The uninstalled official compiler can use the same explicitly selected
    # provider directory as a real workspace; do not copy packages next to it.
    if provider := os.environ.get("CRUCIBLE_TEST_PROVIDER"):
        section = "providers:\n  - type: directory\n    path: " + json.dumps(pathlib.Path(provider).resolve().as_posix()) + "\n"
        manifest.write_text(manifest.read_text().replace("targets:\n", section + "targets:\n", 1))
    text = 'include "api.cb"; import "api.cb";\nfn main(i32 argc, char** argv) -> i32 { Thing item; return helper(2); }\n'
    old_api = "export fn helper(i32 n) -> i32 { return n; }\nexport class Thing { public: i32 value; }\n"
    text += ("fn local_scope(i32 local_value) -> i32 {\n"
             "    { i32 local_value = 2; discard local_value; }\n"
             "    return local_value;\n"
             "}\n"
             "/* braces inside a comment {\n"
             "   still a comment } */\n"
             "fn overloaded(i32 n) -> i32 { return n; }\n"
             "fn overloaded(bool n) -> bool { return n; }\n")
    main.write_text(text)
    api.write_text(old_api)
    dep = root / "dep" / "main.cb"
    unit = root / "dep-src" / "unit.cb"
    dep.parent.mkdir()
    unit.parent.mkdir()
    dep.write_text('module Dep { include "unit.cb"; import "unit.cb"; }')
    dep_text = "export fn answer() -> i32 { return 42; }"
    unit.write_text(dep_text)
    backend = root / "backend" / "main.cb"
    backend.parent.mkdir()
    backend_text = "fn backend_helper(i32 value) -> i32 { return value; }\nexport fn backend_entry() -> i32 { return backend_helper(7); }\n"
    backend.write_text(backend_text)
    text = text.replace('import "api.cb";', 'import "api.cb"; include <dep>; import <Dep>;')
    text = text.replace("helper(2)", "helper(answer())")
    main.write_text(text)
    if editor_mode:
        # External wrapper CBI imports base. A local base target takes
        # precedence and must be built from its current source rather than
        # silently using the stale external archive.
        producer = root / "producer"
        producer.mkdir()
        (producer / "base.cb").write_text('module base { include "base_api.cb"; import "base_api.cb"; }')
        (producer / "base_api.cb").write_text('export fn base_value() -> i32 { return 6; }')
        (producer / "wrapper.cb").write_text(
            'include <base>; module wrapper { include "wrapper_api.cb"; import "wrapper_api.cb"; }')
        (producer / "wrapper_api.cb").write_text(
            'import <base>; export fn wrapped() -> i32 { return base_value() + 1; }')
        producer_manifest = producer / "cinnabar.yaml"
        producer_manifest.write_text(
            'version: "2026.12"\ntargets:\n  wrapper:\n    type: static\n    entry: wrapper.cb\n'
            '  base:\n    type: static\n    entry: base.cb\n')
        produced = subprocess.run([str(exe), "--batch", "build", str(producer_manifest), "wrapper"],
                                  cwd=producer, capture_output=True, timeout=30)
        assert produced.returncode == 0, (produced.stdout, produced.stderr)
        external = producer / ".build" / "debug"
        external_base = external / "base.cbi"
        assert external_base.is_file() and (external / "wrapper.cbi").is_file()
        external_before = (external_base.read_bytes(), external_base.stat().st_mtime_ns)
        (root / "base.cb").write_text('module base { export fn base_value() -> i32 { return 6; } }')
        (root / "transitive.cb").write_text(
            'include <wrapper>; import <wrapper>; fn main(i32 argc, char** argv) -> i32 { return wrapped(); }')
        manifest.write_text(manifest.read_text() +
            '  base:\n    type: static\n    entry: base.cb\n'
            '  transitive:\n    type: executable\n    entry: transitive.cb\n    library-paths:\n      - ' +
            json.dumps(external.as_posix()) + '\n')
    args = [str(exe), "--editor", str(manifest)] if editor_mode else [str(exe), str(manifest)]
    process = Process(args,
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    console = queue.Queue()
    def read_console():
        for line in process.stdout:
            console.put(line.decode(errors="replace").strip())
    console_thread = threading.Thread(target=read_console, daemon=True)
    console_thread.start()

    def connect():
        deadline = time.monotonic() + 30
        if os.name == "nt":
            endpoint = rf"\\.\pipe\Crucible.Lsp.{process.pid}"
        else:
            endpoint = str(pathlib.Path(tempfile.gettempdir()) / f"crucible-{os.geteuid()}" / f"lsp-{process.pid}.sock")
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"Crucible exited before exposing its endpoint: {exit_description(process.returncode)}")
            try:
                if os.name == "nt":
                    from overlapped_pipe import OverlappedPipe
                    stream = OverlappedPipe(endpoint)
                    def write_all(data):
                        # A raw named-pipe write can be shorter than the frame.
                        while data:
                            written = stream.write(data)
                            if not written:
                                raise EOFError("named pipe closed while writing")
                            data = data[written:]
                    return io.BufferedReader(stream), write_all, stream.close
                stream = socket.socket(socket.AF_UNIX)
                try:
                    stream.connect(endpoint)
                    return stream.makefile("rb"), stream.sendall, stream.close
                except OSError:
                    stream.close()
                    raise
            except OSError:
                time.sleep(0.05)
        raise TimeoutError("workspace endpoint not ready")

    def start_connection():
        incoming, write, close = connect()
        messages = queue.Queue()
        def reader():
            try:
                while True:
                    try:
                        header = incoming.readline()
                    except OSError as error:
                        if os.name == "nt" and getattr(error, "winerror", None) in (109, 232, 233):
                            raise EOFError("connection closed") from error
                        raise
                    if not header:
                        raise EOFError("connection closed")
                    assert header.startswith(b"Content-Length:"), header
                    size = int(header.split(b":", 1)[1])
                    assert incoming.readline() in (b"\r\n", b"\n")
                    payload = incoming.read(size)
                    assert len(payload) == size, "truncated LSP frame"
                    messages.put(json.loads(payload))
            except Exception as error:
                messages.put(error)
            finally:
                incoming.close()
                close()
        threading.Thread(target=reader, daemon=True).start()
        return messages, write

    def send(method, params=None, request_id=None):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if request_id is not None:
            msg["id"] = request_id
        body = json.dumps(msg).encode()
        write(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

    def response(request_id):
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, f"response {request_id}")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("id") == request_id:
                assert "error" not in msg, msg
                return msg["result"]

    def opened(path, contents, version=1):
        send("textDocument/didOpen", {"textDocument": {
            "uri": path.as_uri(), "languageId": "cinnabar", "version": version, "text": contents}})

    def tokens(path, request_id):
        send("textDocument/semanticTokens/full", {"textDocument": {"uri": path.as_uri()}}, request_id)
        data = response(request_id)["data"]
        result = []
        line = column = 0
        assert len(data) % 5 == 0
        for i in range(0, len(data), 5):
            dl, dc, length, kind, modifiers = data[i:i+5]
            column = dc if dl else column + dc
            line += dl
            result.append((line, column, length, legend[kind], modifiers))
        return result

    def next_message(deadline, description):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"timed out waiting for {description}")
        try:
            return messages.get(timeout=remaining)
        except queue.Empty as exc:
            raise TimeoutError(f"timed out waiting for {description}") from exc

    def await_product(path):
        deadline = time.monotonic() + 30
        while not path.is_file():
            assert process.poll() is None, "workspace exited before automatic publication"
            if time.monotonic() >= deadline:
                raise TimeoutError(f"workspace did not publish {path.name}")
            time.sleep(.05)
        return path

    try:
        print("LSP: workspace configuration and reconnect", flush=True)
        messages, write = start_connection()
        send("initialize", {"capabilities": {}, "initializationOptions": {"cinnabarWorkspaceOnly": True}}, 40)
        response(40)
        send("initialized", {})
        send("cinnabar/configurations", {}, 41)
        initial_configuration = response(41)
        assert initial_configuration["target"] == "app"
        extension = ".exe" if os.name == "nt" else ""
        expected_app = root / ".build" / "debug" / ("app" + extension)
        assert initial_configuration["launchRunnable"]
        assert initial_configuration["launchCurrentSource"]
        assert initial_configuration["launchRequiresLease"] and pathlib.Path(initial_configuration["launchArtifact"]) == expected_app
        assert pathlib.Path(initial_configuration["launchOutputDirectory"]) == expected_app.parent
        assert pathlib.Path(initial_configuration["launchWorkingDirectory"]) == root
        send("cinnabar/configure", {"target": "dep"}, 42)
        library_configuration = response(42)
        assert library_configuration["target"] == "dep"
        assert library_configuration["configurationRevision"] > initial_configuration["configurationRevision"]
        assert not library_configuration["launchRunnable"] and not library_configuration["launchArtifact"]
        send("cinnabar/launchArtifact", {}, 101)
        library_launch = response(101)
        assert not library_launch["success"] and not library_launch["runnable"], library_launch
        send("shutdown", request_id=43)
        response(43)
        send("exit")
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, "LSP disconnect")
            if isinstance(item, Exception):
                assert isinstance(item, EOFError), item
                break
        assert process.poll() is None, "LSP disconnect must not exit the console"

        print("LSP: semantic navigation and workspace diagnostics", flush=True)
        messages, write = start_connection()
        send("initialize", {"capabilities": {"workspace": {"workspaceEdit": {"documentChanges": True}}}}, 1)
        capabilities = response(1)["capabilities"]
        assert capabilities["definitionProvider"] and capabilities["typeDefinitionProvider"]
        assert capabilities["hoverProvider"] and ":" in capabilities["completionProvider"]["triggerCharacters"]
        assert capabilities["renameProvider"]["prepareProvider"] and capabilities["foldingRangeProvider"]
        legend = capabilities["semanticTokensProvider"]["legend"]["tokenTypes"]
        send("initialized", {})
        send("cinnabar/configurations", {}, 44)
        assert response(44)["target"] == "dep", "configuration must survive reconnect"
        process.stdin.write(b"target app\n")
        process.stdin.flush()
        deadline = time.monotonic() + 30
        while True:
            message = next_message(deadline, "configuration change")
            if isinstance(message, Exception):
                raise message
            if message.get("method") == "cinnabar/configurationsChanged" and message["params"]["target"] == "app":
                snapshot = message["params"]
                assert snapshot["launchRunnable"] and snapshot["launchRequiresLease"] and pathlib.Path(snapshot["launchArtifact"]) == expected_app
                assert pathlib.Path(snapshot["launchOutputDirectory"]) == expected_app.parent
                assert pathlib.Path(snapshot["launchWorkingDirectory"]) == root
                break
        # Automatic workspace startup publishes usable disk targets
        # without an explicit Build/Save or any editor buffers.
        extension = ".exe" if os.name == "nt" else ""
        startup_artifact = await_product(root / ".build" / "debug" / ("app" + extension))
        await_product(root / ".build" / "debug" / "dep.cbi")
        if editor_mode:
            transitive_artifact = await_product(root / ".build" / "debug" / ("transitive" + extension))
            transitive_before = (transitive_artifact.read_bytes(), transitive_artifact.stat().st_mtime_ns)
        send("cinnabar/launchArtifact", {}, 108)
        startup_launch = response(108)
        startup_generation = pathlib.Path(startup_launch["executable"])
        assert startup_launch["success"] and startup_launch["launchLease"] and startup_generation == startup_artifact, startup_launch
        assert startup_generation.parent == startup_artifact.parent and startup_generation.read_bytes() == startup_artifact.read_bytes()
        send("cinnabar/releaseLaunch", {"lease": startup_launch["launchLease"]}, 1008)
        assert response(1008)["released"]
        send("cinnabar/build", {}, 102)
        built = response(102)
        assert built["success"] and built["runnable"], built
        artifact = pathlib.Path(built["executable"])
        assert artifact.is_file()
        if editor_mode:
            editor_interface = root / ".build" / "debug" / "dep.cbi"
            assert editor_interface.is_file()
            editor_interface_before = (editor_interface.read_bytes(), editor_interface.stat().st_mtime_ns)
        send("cinnabar/launchArtifact", {}, 103)
        launch = response(103)
        generation = pathlib.Path(launch["executable"])
        assert launch["success"] and launch["launchLease"] and generation == artifact, launch
        assert generation.read_bytes() == artifact.read_bytes()
        send("cinnabar/releaseLaunch", {"lease": launch["launchLease"]}, 1003)
        assert response(1003)["released"]
        assert launch["workingDirectory"] == built["workingDirectory"], launch
        # Fresh Run is one daemon-owned build+lease RPC, not a second client
        # build command. The already verified disk revision is reusable.
        send("cinnabar/launchArtifact", {"currentSource": True}, 1072)
        fresh_launch = response(1072)
        assert fresh_launch["success"] and fresh_launch["currentSource"] and fresh_launch["buildRevision"], fresh_launch
        assert pathlib.Path(fresh_launch["executable"]) == artifact
        # A real debugger lease holds the current image. A saved edit still
        # compiles privately, and a fresh Run waits for that exact revision.
        import re
        def console_until(predicate):
            deadline = time.monotonic() + 30
            while True:
                line = console.get(timeout=max(0, deadline - time.monotonic()))
                if predicate(line): return line
        def native_requests():
            process.stdin.write(b"stats app\n"); process.stdin.flush()
            line = console_until(lambda value: "artifact_requests=" in value)
            return int(re.search(r"artifact_requests=(\d+)", line).group(1))
        previous_requests = native_requests()
        original_image = artifact.read_bytes()
        changed_text = text.replace("return helper(answer());", "return helper(answer()) + 1;", 1)
        assert changed_text != text
        main.write_text(changed_text)
        send("workspace/didChangeWatchedFiles", {"changes": [{"uri": main.as_uri(), "type": 2}]})
        console_until(lambda line: "[app] Build compiled; publication pending" in line)
        assert native_requests() == previous_requests + 1
        assert artifact.read_bytes() == original_image
        send("cinnabar/launchArtifact", {"currentSource": True}, 1074)
        time.sleep(.15)
        while True:
            try: queued = messages.get_nowait()
            except queue.Empty: break
            if isinstance(queued, Exception): raise queued
            assert queued.get("id") != 1074, queued
        send("cinnabar/releaseLaunch", {"lease": fresh_launch["launchLease"]}, 1073)
        replies = {}
        deadline = time.monotonic() + 30
        while len(replies) != 2:
            item = next_message(deadline, "deferred publication and fresh launch")
            if isinstance(item, Exception): raise item
            if item.get("id") in (1073, 1074):
                assert "error" not in item, item
                replies[item["id"]] = item["result"]
        assert replies[1073]["released"]
        updated = replies[1074]
        assert updated["success"] and updated["currentSource"] and pathlib.Path(updated["executable"]) == artifact, updated
        assert updated["buildRevision"] != fresh_launch["buildRevision"]
        assert subprocess.run([str(artifact)], cwd=root, capture_output=True, timeout=10).returncode == 43
        assert native_requests() == previous_requests + 1, "lease release must publish without another native build"
        send("cinnabar/releaseLaunch", {"lease": updated["launchLease"]}, 1075)
        assert response(1075)["released"]
        main.write_text(text)
        send("workspace/didChangeWatchedFiles", {"changes": [{"uri": main.as_uri(), "type": 2}]})
        console_until(lambda line: "[app] Build succeeded" in line)
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if subprocess.run([str(artifact)], cwd=root, capture_output=True, timeout=10).returncode == 42: break
            time.sleep(.025)
        else: raise AssertionError("original source did not publish after lease regression")
        print("PASS LSP lease defers publication and fresh Run without recompilation", flush=True)

        # The acknowledged destination is metadata; Run must still obtain
        # readiness from the authoritative passive launch request.
        assert pathlib.Path(snapshot["launchArtifact"]) == artifact and pathlib.Path(snapshot["launchOutputDirectory"]) == artifact.parent
        assert snapshot["launchWorkingDirectory"] == built["workingDirectory"]
        opened(main, text)
        before_reconnect_tokens = tokens(main, 1005)
        send("cinnabar/launchArtifact", {}, 1006)
        reconnect_launch = response(1006)
        assert reconnect_launch["success"] and reconnect_launch["launchLease"], reconnect_launch
        retained_generation = pathlib.Path(reconnect_launch["executable"])
        pid = process.pid
        send("shutdown", request_id=1007)
        response(1007)
        send("exit")
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, "exact editor reconnect")
            if isinstance(item, Exception):
                assert isinstance(item, EOFError), item
                break
        assert process.poll() is None and process.pid == pid and retained_generation.is_file()
        messages, write = start_connection()
        send("initialize", {"capabilities": {"workspace": {"workspaceEdit": {"documentChanges": True}}}}, 1010)
        legend = response(1010)["capabilities"]["semanticTokensProvider"]["legend"]["tokenTypes"]
        send("initialized", {})
        send("cinnabar/configurations", {}, 1011)
        assert response(1011)["target"] == "app"
        opened(main, text)
        assert tokens(main, 1012) == before_reconnect_tokens
        send("cinnabar/launchArtifact", {}, 1013)
        reconnected_launch = response(1013)
        assert reconnected_launch["success"] and pathlib.Path(reconnected_launch["executable"]) == retained_generation
        assert reconnected_launch["buildRevision"] == reconnect_launch["buildRevision"]
        for index, leased in enumerate((reconnect_launch, reconnected_launch), 1014):
            send("cinnabar/releaseLaunch", {"lease": leased["launchLease"]}, index)
            assert response(index)["released"]
        deadline = time.monotonic() + 10
        line = ""
        while time.monotonic() < deadline:
            try: line = console.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty: break
            if "editor analysis reused exact resident snapshot" in line: break
        else: raise TimeoutError("resident editor semantic snapshot was not reused")
        assert "editor analysis reused exact resident snapshot" in line, line
        # Navigation must point to the source even with CLI-built libraries.
        for request_id, line, column, expected, start in (
            (30, 0, text.index("include <dep>"), dep, 0),
            (31, 0, text.index("import <Dep>"), dep, 7),
            (32, 1, text.splitlines()[1].index("answer"), unit, dep_text.index("answer")),
        ):
            send("textDocument/definition", {"textDocument": {"uri": main.as_uri()},
                 "position": {"line": line, "character": column}}, request_id)
            definition = response(request_id)
            assert definition["uri"] == expected.as_uri(), definition
            assert definition["range"]["start"] == {"line": 0, "character": start}, definition
        # Go to a file which is not yet open in the editor.
        for request_id, offset in ((25, text.index("include")), (26, text.index("api.cb")),
                                   (27, text.index("import")), (28, text.rindex("api.cb"))):
            send("textDocument/definition", {"textDocument": {"uri": main.as_uri()},
                 "position": {"line": 0, "character": offset}}, request_id)
            definition = response(request_id)
            assert definition["uri"] == api.as_uri(), definition
            assert definition["range"]["start"] == {"line": 0, "character": 0}, definition
        # A dynamically loaded backend is not imported by the active app.
        # Its open implementation must still receive resolved references.
        opened(backend, backend_text)
        backend_tokens = tokens(backend, 70)
        use_column = backend_text.splitlines()[1].index("backend_helper")
        assert any(t[:4] == (1, use_column, len("backend_helper"), "function") and not t[4]
                   for t in backend_tokens), backend_tokens
        send("textDocument/definition", {"textDocument": {"uri": backend.as_uri()},
             "position": {"line": 1, "character": use_column}}, 71)
        definition = response(71)
        assert definition["uri"] == backend.as_uri() and definition["range"]["start"] == {
            "line": 0, "character": backend_text.index("backend_helper")}, definition
        send("cinnabar/configurations", {}, 72)
        assert response(72)["target"] == "app"
        # Supplemental owners must publish their diagnostics too. The active
        # run target does not import this backend; repairing it must clear the
        # diagnostic without a Build, Run, or navigation request.
        broken_backend = (backend_text.replace("backend_helper(7)", "unknown_backend_call(7)")
                          + "fn independently_broken() -> i32 { return unknown_backend_value; }\n")
        send("textDocument/didChange", {"textDocument": {"uri": backend.as_uri(), "version": 2},
                                       "contentChanges": [{"text": broken_backend}]})
        def backend_diagnostics(version, errors):
            deadline = time.monotonic() + 30
            while True:
                message = next_message(deadline, f"backend diagnostics version {version}")
                if isinstance(message, Exception):
                    raise message
                if message.get("method") == "textDocument/publishDiagnostics":
                    packet = message["params"]
                    if packet["uri"] == backend.as_uri() and packet.get("version") == version:
                        if bool(packet["diagnostics"]) == errors:
                            if errors:
                                messages = [item["message"] for item in packet["diagnostics"]]
                                assert any("unknown_backend_call" in item for item in messages), messages
                                assert any("unknown_backend_value" in item for item in messages), messages
                            return
        backend_diagnostics(2, True)
        send("textDocument/didChange", {"textDocument": {"uri": backend.as_uri(), "version": 3},
                                       "contentChanges": [{"text": backend_text}]})
        backend_diagnostics(3, False)
        # A stale duplicate must never overwrite the known-good version.
        send("textDocument/didChange", {"textDocument": {"uri": backend.as_uri(), "version": 2},
                                       "contentChanges": [{"text": broken_backend}]})
        send("textDocument/definition", {"textDocument": {"uri": backend.as_uri()},
             "position": {"line": 1, "character": use_column}}, 73)
        assert response(73)["uri"] == backend.as_uri()
        send("textDocument/didClose", {"textDocument": {"uri": backend.as_uri()}})
        opened(api, old_api)
        assert any(token[3] == "function" and token[4] & 1 for token in tokens(api, 2))
        main_tokens = tokens(main, 3)
        assert any(token[3] == "function" and token[0] == 1 for token in main_tokens)
        assert any(token[3] == "controlKeyword" and token[0] == 1 for token in main_tokens)
        def goto(method, path, line, character, request_id):
            send(method, {"textDocument": {"uri": path.as_uri()},
                          "position": {"line": line, "character": character}}, request_id)
            return response(request_id)
        definition = goto("textDocument/definition", main, 1, text.splitlines()[1].index("helper"), 20)
        assert definition["uri"] == api.as_uri()
        assert definition["range"]["start"] == {"line": 0, "character": old_api.index("helper")}
        assert goto("textDocument/definition", main, 1, text.splitlines()[1].index("helper") + len("helper"), 29) == definition
        completion = goto("textDocument/completion", main, 1, text.splitlines()[1].index("helper") + 2, 50)
        helper = next(item for item in completion["items"] if item["label"] == "helper")
        assert helper["kind"] == 3 and "i32" in helper["detail"]
        assert helper["textEdit"]["range"]["start"]["character"] == text.splitlines()[1].index("helper")
        assert helper["textEdit"]["range"]["end"]["character"] == text.splitlines()[1].index("helper") + len("helper")
        hover = goto("textDocument/hover", main, 1, text.splitlines()[1].index("helper"), 51)
        assert "helper" in hover["contents"]["value"] and "i32" in hover["contents"]["value"]
        assert any(t[3] == "keyword" and t[2] == 3 for t in main_tokens)  # i32
        type_definition = goto("textDocument/typeDefinition", main, 1, text.splitlines()[1].index("item"), 23)
        assert type_definition["uri"] == api.as_uri()
        assert type_definition["range"]["start"] == {"line": 1, "character": 13}
        second_f12 = goto("textDocument/definition", main, 1, text.splitlines()[1].index("item"), 24)
        assert second_f12 == type_definition
        # Refactoring is an exact semantic operation; one workspace edit
        # covers the definition and its resolved use with buffer versions.
        helper_column = text.splitlines()[1].index("helper")
        # A source outside the configured target graph may be included in a
        # different platform/target configuration. Do not silently rename
        # only the active graph if such a file has a potential use.
        inactive = root / "inactive.cb"
        inactive.write_text("fn inactive() -> i32 { return helper(3); }")
        assert goto("textDocument/prepareRename", main, 1, helper_column, 79) is None
        inactive.unlink()
        prepared = goto("textDocument/prepareRename", main, 1, helper_column, 80)
        assert prepared["placeholder"] == "helper", prepared
        def rename(path, line, column, new_name, request_id):
            send("textDocument/rename", {"textDocument": {"uri": path.as_uri()},
                 "position": {"line": line, "character": column}, "newName": new_name}, request_id)
            return response(request_id)
        # A newer version supersedes prepareRename's old snapshot; use the
        # current source and current version, not a stored prepare token.
        send("textDocument/didChange", {"textDocument": {"uri": api.as_uri(), "version": 2},
                                       "contentChanges": [{"text": old_api + "// unsaved version\n"}]})
        assert any(token[3] == "function" for token in tokens(api, 81))
        edit = rename(main, 1, helper_column, "renamed_helper", 82)
        changes = {obj["textDocument"]["uri"]: obj for obj in edit["documentChanges"]}
        assert set(changes) == {main.as_uri(), api.as_uri()}, edit
        assert changes[main.as_uri()]["textDocument"]["version"] == 1
        assert changes[api.as_uri()]["textDocument"]["version"] == 2
        for uri, line, column in ((main.as_uri(), 1, helper_column), (api.as_uri(), 0, old_api.index("helper"))):
            assert changes[uri]["edits"] == [{"range": {
                "start": {"line": line, "character": column},
                "end": {"line": line, "character": column + len("helper")}}, "newText": "renamed_helper"}]
        # The same-spelled nested local is a different declaration. Only
        # the outer parameter and its resolved use are edited.
        local_column = text.splitlines()[4].index("local_value")
        local_edit = rename(main, 4, local_column, "renamed_local", 83)
        local_changes = local_edit["documentChanges"]
        assert len(local_changes) == 1 and local_changes[0]["textDocument"]["uri"] == main.as_uri(), local_edit
        assert {obj["range"]["start"]["line"] for obj in local_changes[0]["edits"]} == {2, 4}, local_edit
        assert len(local_changes[0]["edits"]) == 2, local_edit
        inner_column = text.splitlines()[3].rindex("local_value")
        inner_edit = rename(main, 3, inner_column, "renamed_inner", 87)
        inner_changes = inner_edit["documentChanges"]
        assert len(inner_changes) == 1 and len(inner_changes[0]["edits"]) == 2, inner_edit
        assert all(obj["range"]["start"]["line"] == 3 for obj in inner_changes[0]["edits"]), inner_edit
        # Overloaded function families are not a safe individual edit.
        assert goto("textDocument/prepareRename", main, 8,
                    text.splitlines()[8].index("overloaded"), 84) is None
        send("textDocument/rename", {"textDocument": {"uri": main.as_uri()},
             "position": {"line": 1, "character": helper_column}, "newName": "answer"}, 85)
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, "rename collision rejection")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("id") == 85:
                assert msg["error"]["code"] == -32602, msg
                break
        send("textDocument/foldingRange", {"textDocument": {"uri": main.as_uri()}}, 86)
        folds = response(86)
        assert any(f["startLine"] == 2 and f["endLine"] == 5 and f["kind"] == "region" for f in folds), folds
        assert any(f["startLine"] == 6 and f["endLine"] == 7 and f["kind"] == "comment" for f in folds), folds
        # Change the second buffer without saving. Its old version must not win.
        new_api = old_api.replace("helper", "changed")
        send("textDocument/didChange", {"textDocument": {"uri": api.as_uri(), "version": 3},
            "contentChanges": [{"range": {"start": {"line": 0, "character": 10},
                                          "end": {"line": 0, "character": 16}}, "text": "changed"}]})
        assert any(t[:4] == (0, 10, 7, "function") for t in tokens(api, 4))
        assert api.read_text() == old_api
        # The first document has its own version sequence.
        edited = text.replace("helper", "changed")
        send("textDocument/didChange", {"textDocument": {"uri": main.as_uri(), "version": 2},
                                      "contentChanges": [{"text": edited}]})
        assert any(t[2] == 7 and t[3] == "function" for t in tokens(main, 5))
        # Bursts overwrite pending work; navigation must refer to the final
        # snapshot, never to an earlier intermediate edit.
        for version in range(3, 43):
            burst = edited if version == 42 else edited.replace("changed", "intermediate_" + str(version))
            send("textDocument/didChange", {"textDocument": {"uri": main.as_uri(), "version": version},
                                           "contentChanges": [{"text": burst}]})
        final = goto("textDocument/definition", main, 1, edited.splitlines()[1].index("changed"), 52)
        assert final["uri"] == api.as_uri(), final
        assert final["range"]["start"] == {"line": 0, "character": 10}, final
        send("textDocument/didClose", {"textDocument": {"uri": api.as_uri()}})
        assert any(t[:4] == (0, 10, 6, "function") for t in tokens(api, 6))
        # A dependency error is a normal failed build result with structured
        # snapshot diagnostics, not a JSON-RPC exception containing console text.
        broken_dep = "export fn answer() -> i32 { return +; }"
        opened(unit, broken_dep)
        # The opened broken buffer belongs to editor analysis only. It
        # receives semantic diagnostics but must not replace the valid disk
        # dependency with a native failed build until an explicit Build.
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, "dependency overlay diagnostics")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("method") == "cinnabar/buildDiagnostics":
                reports = msg["params"]["targets"]
                assert not any(report["target"] == "dep" and not report["success"] and
                               "unit.cb" in report["diagnostics"] for report in reports), reports
            if msg.get("method") == "textDocument/publishDiagnostics":
                packet = msg["params"]
                if packet["uri"] == unit.as_uri() and packet["diagnostics"]:
                    break
            assert time.monotonic() < deadline, "editor dependency diagnostics not received"
        # Run/Debug must keep the last published executable even with broken
        # source/dependencies. This request must not publish replacement bytes.
        original_bytes = artifact.read_bytes()
        original_time = artifact.stat().st_mtime_ns
        send("cinnabar/launchArtifact", {}, 104)
        launch = response(104)
        assert launch["success"] and pathlib.Path(launch["executable"]).read_bytes() == original_bytes, launch
        send("cinnabar/releaseLaunch", {"lease": launch["launchLease"]}, 1004)
        assert response(1004)["released"]
        assert artifact.read_bytes() == original_bytes and artifact.stat().st_mtime_ns == original_time
        if editor_mode:
            assert (editor_interface.read_bytes(), editor_interface.stat().st_mtime_ns) == editor_interface_before
        send("cinnabar/build", {}, 45)
        failed = response(45)
        assert not failed["success"] and failed["target"] == "dep", failed
        items = json.loads(failed["diagnostics"])["diagnostics"]
        assert any(item["code"] == "CAT1001" and item["location"]["line"] == 0
                   and "unit.cb" in item["location"]["path"] for item in items), items
        send("textDocument/didClose", {"textDocument": {"uri": unit.as_uri()}})
        if editor_mode:
            base_source = root / "base.cb"
            base_source.write_text('module base { export fn base_value() -> i32 { return true; } }')
            send("workspace/didChangeWatchedFiles", {"changes": [{"uri": base_source.as_uri(), "type": 2}]})
            # A saved dependency failure is a native disk-build diagnostic,
            # unlike the previous unsaved dependency overlay.
            deadline = time.monotonic() + 30
            while True:
                msg = next_message(deadline, "saved dependency build diagnostics")
                if isinstance(msg, Exception):
                    raise msg
                if msg.get("method") == "cinnabar/buildDiagnostics":
                    if any(report["target"] == "base" and not report["success"]
                           for report in msg["params"]["targets"]):
                        break
            send("cinnabar/configure", {"target": "transitive"}, 109)
            assert response(109)["target"] == "transitive"
            # Saving an owner blocked by a failed prerequisite must still
            # produce a terminal save result for that owner (not hang).
            send("textDocument/didSave", {"textDocument": {"uri": (root / "transitive.cb").as_uri()}})
            deadline = time.monotonic() + 30
            while True:
                msg = next_message(deadline, "dependency-blocked saved target")
                if isinstance(msg, Exception):
                    raise msg
                if msg.get("method") == "cinnabar/saveBuild" and msg["params"]["target"] == "transitive":
                    blocked = msg["params"]
                    assert not blocked["success"] and not blocked["executable"] and not blocked["deferred"], blocked
                    assert "base" in blocked["message"] or "base.cb" in blocked["diagnostics"], blocked
                    break
            send("cinnabar/build", {}, 110)
            rejected = response(110)
            assert not rejected["success"] and rejected["target"] == "base", rejected
            items = json.loads(rejected["diagnostics"])["diagnostics"]
            assert any(item["code"] == "CAT1006" and "base.cb" in item["location"]["path"] for item in items), items
            assert not (root / ".build" / "debug" / "base.cbi").exists()
            assert (external_base.read_bytes(), external_base.stat().st_mtime_ns) == external_before
            send("cinnabar/launchArtifact", {}, 111)
            old_transitive = response(111)
            assert not old_transitive["success"] and not old_transitive["executable"], old_transitive
            assert (transitive_artifact.read_bytes(), transitive_artifact.stat().st_mtime_ns) == transitive_before
            send("cinnabar/configure", {"target": "app"}, 112)
            assert response(112)["target"] == "app"
        # Configuration is read again on a saved manifest notification, not IDE restart.
        next_manifest = manifest.read_text() + "  second:\n    type: executable\n    entry: main.cb\n"
        manifest.write_text(next_manifest + "  missing:\n    type: executable\n    entry: broken.cb\n")
        (root / "broken.cb").write_text("fn main() -> i32 { return +; }")
        send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
        send("cinnabar/configurations", {}, 21)
        config = response(21)
        assert "second" in config["targets"], config
        send("cinnabar/configure", {"target": "second"}, 22)
        assert response(22)["target"] == "second"
        send("cinnabar/configure", {"target": "missing"}, 105)
        missing_configuration = response(105)
        assert missing_configuration["target"] == "missing"
        assert missing_configuration["launchRunnable"]
        assert missing_configuration["launchRequiresLease"] and pathlib.Path(missing_configuration["launchArtifact"]).name == "missing" + extension
        assert pathlib.Path(missing_configuration["launchOutputDirectory"]) == root / ".build" / "debug"
        send("cinnabar/launchArtifact", {}, 106)
        missing = response(106)
        assert not missing["success"] and missing["runnable"] and not missing["executable"], missing
        manifest.write_text(next_manifest)
        send("workspace/didChangeWatchedFiles", {"changes": [{"uri": manifest.as_uri(), "type": 2}]})
        send("cinnabar/configure", {"target": "second"}, 107)
        assert response(107)["target"] == "second"
        # A variant carries its acknowledged output directory, never a
        # launchable canonical filename.
        send("cinnabar/configure", {"target": "second", "profile": "release", "platform": "windows"}, 121)
        variant = response(121)
        assert variant["launchRunnable"] and variant["profile"] == "release" and variant["platform"] == "windows", variant
        assert variant["launchRequiresLease"] and pathlib.Path(variant["launchArtifact"]).name == "second.exe"
        assert pathlib.Path(variant["launchOutputDirectory"]) == root / ".build" / "release" / "windows", variant
        send("shutdown", request_id=7)
        response(7)
        send("exit")
        deadline = time.monotonic() + 30
        while True:
            item = next_message(deadline, "LSP disconnect")
            if isinstance(item, Exception):
                assert isinstance(item, EOFError), item
                break
        assert process.poll() is None
        print("LSP: Visual Studio semantic tokens and incremental edits", flush=True)
        messages, write = start_connection()
        send("initialize", {"capabilities": {}, "initializationOptions": {"cinnabarVisualStudio": True}}, 60)
        response(60)
        send("initialized", {})
        opened(main, text)
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, "immediate lexical highlighting")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("method") == "cinnabar/semanticTokens":
                packet = msg["params"]
                if packet["uri"] == main.as_uri() and not packet["complete"]:
                    assert packet["data"], packet
                    break
            assert time.monotonic() < deadline, "immediate lexical highlighting not received"
        # Complete VS packets carry the same snapshot's folding ranges;
        # the ordinary function body is marked as an implementation.
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, "semantic folding ranges")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("method") == "cinnabar/semanticTokens":
                packet = msg["params"]
                if packet["uri"] == main.as_uri() and packet["complete"]:
                    assert any(f["startLine"] == 2 and f["endLine"] == 5 and f.get("implementation")
                               for f in packet["foldingRanges"]), packet
                    break
        opened(backend, backend_text)
        deadline = time.monotonic() + 30
        while True:
            msg = next_message(deadline, "backend semantic tokens")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("method") == "cinnabar/semanticTokens":
                packet = msg["params"]
                if packet["uri"] == backend.as_uri() and packet["complete"]:
                    line = column = 0
                    found = False
                    data = packet["data"]
                    for i in range(0, len(data), 5):
                        dl, dc, length, kind, modifiers = data[i:i+5]
                        column = dc if dl else column + dc
                        line += dl
                        if (line, column, length, packet["legend"][kind]) == (
                                1, use_column, len("backend_helper"), "function") and not modifiers:
                            found = True
                    assert found, packet
                    break
            assert time.monotonic() < deadline, "backend semantic highlighting not received"
        send("textDocument/didClose", {"textDocument": {"uri": backend.as_uri()}})
        # A burst of incremental edits must be applied in order. The final
        # version removes the invalid prefix from every intermediate version.
        frames = []
        def append_edit(version, end, replacement):
            body = json.dumps({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": main.as_uri(), "version": version},
                "contentChanges": [{"range": {"start": {"line": 0, "character": 0},
                    "end": {"line": 0, "character": end}}, "text": replacement}]}}).encode()
            frames.append(f"Content-Length: {len(body)}\r\n\r\n".encode() + body)
        for version in range(2, 42):
            append_edit(version, 0, "x")
        append_edit(42, 40, "")
        write(b"".join(frames))
        deadline = time.monotonic() + 30
        last_version = 1
        while True:
            msg = next_message(deadline, "latest incremental semantic tokens")
            if isinstance(msg, Exception):
                raise msg
            if msg.get("method") == "cinnabar/semanticTokens" and msg["params"]["uri"] == main.as_uri():
                packet = msg["params"]
                assert packet["version"] >= last_version, packet
                last_version = packet["version"]
                if last_version == 42:
                    assert packet["data"], packet
                    break
            assert time.monotonic() < deadline, "latest incremental edit was not analyzed"
        if editor_mode:
            # The prior editor-only overlay intentionally differs from disk.
            # Close it before testing a fresh saved-source launch.
            send("textDocument/didClose", {"textDocument": {"uri": main.as_uri()}})
            from save_build import verify_save_build
            verify_save_build(root, manifest, process, console, send, response, opened, next_message)
        send("shutdown", request_id=61)
        response(61)
        send("exit")
        process.stdin.write(b"exit\n")
        process.stdin.flush()
        assert process.wait(timeout=30) == 0, exit_description(process.returncode)
    finally:
        failed = sys.exc_info()[0] is not None
        original_exit = process.poll()
        try:
            process.close_tree()
        finally:
            console_thread.join(timeout=5)
            if failed:
                print(f"Crucible exit: {exit_description(original_exit)}; console output:", file=sys.stderr)
                while not console.empty():
                    print(console.get_nowait(), file=sys.stderr)
            try:
                process.stdin.close()
            except BrokenPipeError:
                pass
            process.stdout.close()
