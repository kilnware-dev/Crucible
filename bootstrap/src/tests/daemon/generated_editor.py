"""Real RTSLC shader/CBI editor regression (local Unix socket or Windows named pipe).

Usage: generated_editor.py crucible rtslc path/to/01-triangle/shader.rtsl [--point-only]
No native window or graphics driver is needed. The test uses the real triangle
shader and its Point interface, with a minimal executable consumer.
"""
import json
import os
import pathlib
import shlex
import shutil
import io
import socket
import subprocess
import sys
import tempfile
import time

compiler, generator, original_shader = map(lambda value: pathlib.Path(value).resolve(), sys.argv[1:4])
point_only = "--point-only" in sys.argv[4:]
windows = os.name == 'nt'
creationflags = subprocess.CREATE_NO_WINDOW if windows else 0

with tempfile.TemporaryDirectory(prefix='generated-editor-') as directory:
    root = pathlib.Path(directory).resolve()
    source = root / 'shader.rtsl'
    source.write_bytes(original_shader.read_bytes())
    counter = root / 'invocations'
    tool = root / ('rtslc.exe' if windows else 'rtslc-wrapper')
    if windows:
        shutil.copy2(generator, tool)
    else:
        tool.write_text('#!/bin/sh\nprintf x >> ' + shlex.quote(str(counter)) + '\nexec ' + shlex.quote(str(generator)) + ' "$@"\n')
        tool.chmod(0o700)
    main = root / 'main.cb'
    main_text = ('include "shader.rtsl";\nimport "shader.rtsl";\n'
                 'fn main(i32 argc, char** argv) -> i32 {\n    Point[3] vertex_data;\n'
                 '    vertex_data[0].position[0] = 0.0;\n    return 0;\n}\n')
    main.write_text(main_text)
    manifest = root / 'cinnabar.yaml'
    manifest.write_text('version: "2026.12"\ndefault_target: triangle\n'
                        'profiles:\n  debug:\n    optimization: O0\n    proofs: false\n'
                        'interface-generators:\n  .rtsl: ' + json.dumps(tool.as_posix()) + '\n'
                        'targets:\n  triangle:\n    type: executable\n    entry: main.cb\n')
    cache = root / '.build' / '.crucible-generated'
    executable = root / '.build' / 'debug' / ('triangle.exe' if windows else 'triangle')

    def build():
        # Batch builds deliberately do not persist workspace receipts. Start
        # the same resident workspace scheduler used by the IDE, without LSP.
        log = root / 'build.log'
        with log.open('wb') as output:
            process = subprocess.Popen([str(compiler), '--plain', '--no-lsp', str(manifest)], cwd=root,
                                       stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT,
                                       creationflags=creationflags)
        try:
            deadline = time.monotonic() + 60
            while True:
                report = log.read_bytes()
                assert b'[triangle] Build failed' not in report, report.decode(errors='replace')
                if b'[triangle] Build succeeded' in report:
                    break
                assert process.poll() is None and time.monotonic() < deadline, report.decode(errors='replace')
                time.sleep(.025)
            process.stdin.write(b'exit\n'); process.stdin.flush()
            assert process.wait(timeout=15) == 0, log.read_text()
        finally:
            if process.poll() is None:
                process.terminate(); process.wait(timeout=10)
        assert executable.is_file()
        assert list((root / '.build' / 'debug' / '.crucible-receipts').glob('*.json'))
        assert subprocess.run([str(executable)], cwd=root, timeout=10, creationflags=creationflags).returncode == 0

    def count():
        return len(counter.read_bytes()) if counter.exists() else 0

    def assert_count(expected):
        if not windows:
            assert count() == expected, count()

    def cache_state():
        return {p.name: (p.stat().st_mtime_ns, p.read_bytes()) for p in cache.glob('*.snapshot')}

    def inspect(overlay_test=False):
        log = root / 'console.log'
        before = cache_state()
        with log.open('wb') as output:
            process = subprocess.Popen([str(compiler), '--editor', str(manifest)], cwd=root,
                                       stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT, creationflags=creationflags)
        stream = None
        try:
            deadline = time.monotonic() + 30
            if windows:
                from overlapped_pipe import OverlappedPipe
                endpoint = rf'\\.\pipe\Crucible.Lsp.{process.pid}'
                while True:
                    try:
                        stream = OverlappedPipe(endpoint)
                        break
                    except OSError:
                        assert process.poll() is None and time.monotonic() < deadline, log.read_text()
                        time.sleep(.05)
                incoming = io.BufferedReader(stream)
                def write_all(data):
                    while data:
                        written = stream.write(data)
                        assert written, 'named pipe closed'
                        data = data[written:]
            else:
                endpoint = pathlib.Path(tempfile.gettempdir()) / f'crucible-{os.geteuid()}' / f'lsp-{process.pid}.sock'
                stream = socket.socket(socket.AF_UNIX)
                stream.settimeout(30)
                while True:
                    try:
                        stream.connect(str(endpoint))
                        break
                    except OSError:
                        assert process.poll() is None and time.monotonic() < deadline, log.read_text()
                        time.sleep(.05)
                incoming = stream.makefile('rb')
                write_all = stream.sendall
            with incoming:
                def send(method, params=None, request_id=None):
                    message = {'jsonrpc': '2.0', 'method': method}
                    if params is not None:
                        message['params'] = params
                    if request_id is not None:
                        message['id'] = request_id
                    data = json.dumps(message).encode()
                    write_all(f'Content-Length: {len(data)}\r\n\r\n'.encode() + data)

                def response(request_id):
                    while True:
                        header = incoming.readline()
                        assert header.startswith(b'Content-Length:'), (header, log.read_text())
                        length = int(header.split(b':', 1)[1])
                        assert incoming.readline() in (b'\r\n', b'\n')
                        message = json.loads(incoming.read(length))
                        if message.get('id') == request_id:
                            assert 'error' not in message, message
                            return message['result']
                        if 'method' in message and 'id' in message:
                            data = json.dumps({'jsonrpc':'2.0','id':message['id'],'result':None}).encode()
                            write_all(f'Content-Length: {len(data)}\r\n\r\n'.encode() + data)

                send('initialize', {'capabilities': {}}, 1)
                legend = response(1)['capabilities']['semanticTokensProvider']['legend']['tokenTypes']
                send('initialized', {})
                send('cinnabar/configurations', {}, 11)
                initial = response(11)
                assert not initial['error'] and initial['target'] == 'triangle'
                assert initial['profile'] == 'debug' and initial['platform'] == 'host'
                assert initial['launchRunnable'] and initial['launchRequiresLease'] and pathlib.Path(initial['launchArtifact']) == executable
                assert pathlib.Path(initial['launchOutputDirectory']) == executable.parent
                assert pathlib.Path(initial['launchWorkingDirectory']) == root
                send('textDocument/didOpen', {'textDocument': {'uri':main.as_uri(), 'languageId':'cinnabar',
                     'version':1, 'text':main_text}})

                def point_is_class(request_id):
                    send('textDocument/semanticTokens/full', {'textDocument': {'uri':main.as_uri()}}, request_id)
                    data = response(request_id)['data']
                    line = column = 0
                    for i in range(0, len(data), 5):
                        dl, dc, length, kind, _ = data[i:i+5]
                        column = dc if dl else column + dc
                        line += dl
                        if line == 3 and column == 4 and length == 5:
                            return legend[kind] in ('class', 'type', 'struct')
                    return False

                assert point_is_class(2), log.read_text()
                if overlay_test:
                    send('textDocument/didOpen', {'textDocument': {'uri':source.as_uri(), 'languageId':'rtsl',
                         'version':1, 'text':source.read_text()+'\n// unsaved shader edit\n'}})
                    assert not point_is_class(3), 'stale shader CBI exposed a Point type'
                    send('textDocument/didClose', {'textDocument': {'uri':source.as_uri()}})
                    assert point_is_class(4), log.read_text()
                send('cinnabar/configurations', {}, 12)
                latest = response(12)
                assert latest['configurationRevision'] > initial['configurationRevision']
                assert latest['launchArtifact'] == initial['launchArtifact'] and latest['launchWorkingDirectory'] == initial['launchWorkingDirectory']
                send('shutdown', request_id=5); response(5); send('exit')
        finally:
            if stream is not None:
                stream.close()
            if process.poll() is None:
                process.stdin.write(b'exit\n'); process.stdin.flush()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.terminate(); process.wait(timeout=10)
        assert process.returncode == 0, log.read_text()
        assert cache_state() == before, 'passive editor changed generated snapshots'

    build()
    assert_count(1)
    snapshots = set(cache.glob('*.snapshot'))
    assert len(snapshots) == 1, snapshots
    inspect(overlay_test=True)
    assert_count(1)
    print('PASS real Triangle Point semantic classification across separate build and editor sessions; unsaved shader mismatch rejected; passive snapshots unchanged', flush=True)
    print('PASS cached launch metadata matches acknowledged configuration and revision', flush=True)
    if point_only:
        sys.exit(0)

    source.write_text(source.read_text() + '\n// saved shader edit\n')
    build()
    assert_count(2)
    next_snapshots = set(cache.glob('*.snapshot')) - snapshots
    assert len(next_snapshots) == 1, next_snapshots
    inspect()
    assert_count(2)
    print('PASS saved shader edit published a distinct exact-input snapshot', flush=True)

    newest = next(iter(next_snapshots))
    newest.write_bytes(b'corrupt')
    build()
    assert_count(3)
    assert newest.stat().st_size > 7
    inspect()
    assert_count(3)
    print('PASS corrupt cache invalidates persisted build receipt and is regenerated explicitly', flush=True)

    if windows:
        # An appended PE overlay changes exact file bytes without altering code.
        with tool.open('ab') as out:
            out.write(b'changed generator test overlay')
    else:
        tool.write_text(tool.read_text() + '\n# changed tool contents\n')
    build()
    assert_count(4)
    assert len(set(cache.glob('*.snapshot'))) == 3
    inspect()
    assert_count(4)
    print('PASS generator executable byte change invalidates prior CBI snapshot', flush=True)
