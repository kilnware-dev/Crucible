"""Exercise the stdio MCP proxy and its opt-in live workspace."""
import json
import os
import pathlib
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time

exe = pathlib.Path(sys.argv[1]).resolve()

def protocol(identity, lines):
    data = "\n".join(line if isinstance(line, str) else json.dumps(line) for line in lines) + "\n"
    proc = subprocess.run([str(exe), "--mcp", "--workspace", identity],
                          input=data, encoding="utf-8", capture_output=True, timeout=30)
    return proc.returncode, [json.loads(line) for line in proc.stdout.splitlines()]

def call(id, method, params=None):
    return {"jsonrpc": "2.0", "id": id, "method": method, "params": params or {}}

initialize = call(1, "initialize", {"protocolVersion": "2025-11-25",
                                    "capabilities": {}, "clientInfo": {"name": "test", "version": "1"}})
initialized = {"jsonrpc": "2.0", "method": "notifications/initialized"}
rc, responses = protocol("0", [
    "not-json", call(0, "tools/list"), initialize, initialized,
    call(2, "tools/list"), call("id", "ping"),
    call(3, "tools/call", {"name": "run", "arguments": {}}),
    call(4, "tools/call", {"name": "status", "arguments": {"target": "app", "path": "/etc/passwd"}}),
    call(5, "tools/call", {"name": "workspace"}),
])
assert rc == 0
assert [r.get("error", {}).get("code") for r in responses[:2]] == [-32700, -32600]
assert responses[2]["result"]["protocolVersion"] == "2025-11-25"
assert [t["name"] for t in responses[3]["result"]["tools"]] == ["workspace", "status", "diagnostics", "state_proofs", "editor_analysis"]
assert responses[4]["id"] == "id"
assert responses[5]["error"]["code"] == responses[6]["error"]["code"] == -32602
assert responses[7]["result"]["isError"]
rc, responses = protocol("0", ["[" * 70 + "0" + "]" * 70, initialize, initialized, call(6, "ping")])
assert rc == 0 and responses[0]["error"]["code"] == -32700 and responses[-1]["result"] == {}
rc, responses = protocol("0", [initialize, initialized,
    call(8, "tools/call", {"name": "editor_analysis", "arguments": {"target": "app", "editorEpoch": "1"}}),
    call(9, "tools/call", {"name": "editor_analysis", "arguments": {"target": "app", "path": "/etc/passwd"}}),
    call(10, "tools/call", {"name": "editor_analysis", "arguments": {"target": "app"}})])
assert rc == 0 and responses[1]["error"]["code"] == responses[2]["error"]["code"] == -32602
assert responses[3]["result"]["isError"]
rc, responses = protocol("../other", [])
assert rc == 2 and not responses
rc, responses = protocol("0", [" " * (1024 * 1024 + 1)])
assert rc == 2 and responses[0]["error"]["code"] == -32600
print("PASS MCP stdio protocol, malformed requests, unavailable endpoint, restricted tools")

try:
    from mcp import ClientSession, StdioServerParameters
    from mcp.client.stdio import stdio_client
    import anyio
except ImportError:
    print("Optional standard MCP Python SDK not installed")
else:
    async def protocol_sdk():
        params = StdioServerParameters(command=str(exe), args=["--mcp", "--workspace", "0"])
        async with stdio_client(params) as (read_stream, write_stream):
            async with ClientSession(read_stream, write_stream) as client:
                await client.initialize()
                listed = await client.list_tools()
                assert {tool.name for tool in listed.tools} == {"workspace", "status", "diagnostics", "state_proofs", "editor_analysis"}
                result = await client.call_tool("workspace", {})
                assert result.isError
    anyio.run(protocol_sdk)
    print("PASS standard MCP SDK wire protocol and unavailable workspace")

if "--protocol-only" in sys.argv:
    sys.exit(0)

with tempfile.TemporaryDirectory() as directory:
    root = pathlib.Path(directory)
    source = root / "main.cb"
    source.write_text("fn main(i32 argc, char** argv) -> i32 { return 0; }\n")
    manifest = root / "cinnabar.yaml"
    manifest.write_text('version: "12-2026"\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    proc = subprocess.Popen([str(exe), "--enable-mcp", str(manifest)], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8")
    outputs = queue.Queue()
    def read():
        for line in proc.stdout:
            outputs.put(line.strip())
    threading.Thread(target=read, daemon=True).start()
    try:
        identity = None
        startup_lines = []
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and identity is None:
            try:
                line = outputs.get(timeout=0.25)
                startup_lines.append(line)
                if line.startswith("MCP workspace: "):
                    identity = line.split(": ", 1)[1]
            except queue.Empty:
                if proc.poll() is not None:
                    raise RuntimeError("workspace stopped before MCP startup: " + "\n".join(startup_lines))
        assert identity is not None
        def query(name, arguments=None):
            code, result = protocol(identity, [initialize, initialized, call(2, "tools/call",
                {"name": name, "arguments": arguments or {}})])
            assert code == 0 and not result[-1]["result"]["isError"], result
            return json.loads(result[-1]["result"]["content"][0]["text"])
        assert query("workspace")["targets"] == [{"active": True, "kind": "executable", "name": "app"}]
        before = query("status", {"target": "app"})
        assert before["workspace"] == identity
        assert query("diagnostics", {"target": "app", "revision": "0"})["state"] in ("stale", "pending")
        # A shell command addresses the same coordinator, not a second compilation.
        proc.stdin.write("check app\n")
        proc.stdin.flush()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            status = query("status", {"target": "app"})
            if status["state"] == "ready":
                break
            time.sleep(0.1)
        assert status["state"] == "ready"
        assert query("diagnostics", {"target": "app", "revision": status["revision"]})["state"] == "ready"
        # Connect an actual LSP editor, change only its unsaved buffer, and
        # observe the revision through the MCP proxy while LSP stays connected.
        import io
        if os.name == "nt":
            pipe = open(rf"\\.\pipe\Crucible.Lsp.{proc.pid}", "r+b", buffering=0)
            reader = io.BufferedReader(pipe)
            def write(data):
                while data:
                    count = pipe.write(data)
                    assert count
                    data = data[count:]
            close = pipe.close
        else:
            peer = socket.socket(socket.AF_UNIX)
            peer.settimeout(15)
            peer.connect(str(pathlib.Path(tempfile.gettempdir()) / f"crucible-{os.geteuid()}" / f"lsp-{proc.pid}.sock"))
            reader = peer.makefile("rb")
            write = peer.sendall
            close = peer.close
        def send_lsp(packet):
            payload = json.dumps(packet).encode()
            write(f"Content-Length: {len(payload)}\r\n\r\n".encode() + payload)
        def read_lsp():
            headers = {}
            while True:
                line = reader.readline()
                assert line
                if line == b"\r\n":
                    break
                key, value = line.decode().split(":", 1)
                headers[key.lower()] = value.strip()
            return json.loads(reader.read(int(headers["content-length"])))
        def response(id):
            while True:
                packet = read_lsp()
                if packet.get("id") == id:
                    return packet
        try:
            send_lsp(call(19, "initialize", {"capabilities": {}}))
            assert "result" in response(19)
            send_lsp({"jsonrpc": "2.0", "method": "initialized", "params": {}})
            send_lsp({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {
                "textDocument": {"uri": source.as_uri(), "languageId": "cinnabar", "version": 1,
                                 "text": "fn main(i32 argc, char** argv) -> i32 { return unknown_symbol; }\n"}}})
            deadline = time.monotonic() + 20
            changed = None
            while time.monotonic() < deadline:
                changed = query("status", {"target": "app"})
                if changed.get("revision") not in (None, status["revision"]):
                    break
                time.sleep(0.1)
            assert changed and changed.get("revision") not in (None, status["revision"])
            assert query("diagnostics", {"target": "app", "revision": status["revision"]})["state"] in ("pending", "stale")
            assert source.read_text().endswith("return 0; }\n")
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                analysis = query("editor_analysis", {"target": "app"})
                if analysis["state"] == "ready":
                    break
                time.sleep(0.1)
            assert analysis["state"] == "ready", analysis
            assert analysis["documents"][0]["version"] == 1
            assert "unknown_symbol" in json.dumps(analysis["documents"][0]["diagnostics"])
            assert analysis["documents"][0]["path"] == "main.cb"
            expected = {"target": "app", "editorEpoch": analysis["editorEpoch"], "editorGeneration": analysis["editorGeneration"]}
            assert query("editor_analysis", expected)["state"] == "ready"
            send_lsp({"jsonrpc": "2.0", "method": "textDocument/didChange", "params": {
                "textDocument": {"uri": source.as_uri(), "version": 2},
                "contentChanges": [{"text": "fn main(i32 argc, char** argv) -> i32 { return 7; }\n"}]}})
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                updated = query("editor_analysis", {"target": "app"})
                if updated["state"] == "ready" and updated["editorGeneration"] != analysis["editorGeneration"]:
                    break
                time.sleep(0.1)
            assert updated["state"] == "ready" and updated["documents"][0]["version"] == 2, updated
            assert not updated["documents"][0]["diagnostics"]
            assert query("editor_analysis", expected)["state"] == "stale"
            send_lsp(call(20, "shutdown"))
            response(20)
            send_lsp({"jsonrpc": "2.0", "method": "exit"})
        finally:
            reader.close()
            close()
        print("PASS MCP sees same active revision as unsaved LSP editor")
        # Standard SDK is an additional integration witness when installed.
        try:
            from mcp import ClientSession, StdioServerParameters
            from mcp.client.stdio import stdio_client
            import anyio
        except ImportError:
            print("Optional standard MCP Python SDK not installed")
        else:
            async def sdk():
                params = StdioServerParameters(command=str(exe), args=["--mcp", "--workspace", identity])
                async with stdio_client(params) as (read_stream, write_stream):
                    async with ClientSession(read_stream, write_stream) as client:
                        await client.initialize()
                        listed = await client.list_tools()
                        assert {tool.name for tool in listed.tools} == {"workspace", "status", "diagnostics", "state_proofs", "editor_analysis"}
                        result = await client.call_tool("workspace", {})
                        assert not result.isError and json.loads(result.content[0].text)["workspace"] == identity
            anyio.run(sdk)
            print("PASS standard MCP SDK against live workspace")
        print("PASS live MCP workspace current target and revision")
    finally:
        if proc.poll() is None:
            proc.stdin.write("exit\n")
            proc.stdin.flush()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
