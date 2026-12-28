"""Exercise the Linux self-hosted lexer entry point; pass its binary as argv[1]."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

executable = os.fsencode(os.path.abspath(sys.argv[1]))

def run(*args):
    return subprocess.run([executable, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE)

with tempfile.TemporaryDirectory() as directory:
    root = os.fsencode(directory)
    path = root + '/ångström.cb'.encode()
    Path(os.fsdecode(path)).write_bytes(b' ' * 5000 + b'fn main() {}\n')
    result = run(b'--lex', path)
    assert result.returncode == 0 and result.stderr == b'', result
    assert result.stdout == (b'32 5000 2 0 fn\n2 5003 4 1 main\n133 5007 1 0 (\n'
                             b'134 5008 1 0 )\n131 5010 1 0 {\n132 5011 1 0 }\n'
                             b'0 5013 0 0 \n'), result.stdout
    # The first available descriptor may be zero: it is not the closed sentinel.
    with open(os.devnull, "rb") as unused:
        result = subprocess.run([executable, b"--lex", path], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, preexec_fn=lambda: os.close(0))
    assert result.returncode == 0 and result.stderr == b'', result
    assert result.stdout.startswith(b"32 5000 2 0 fn\n"), result.stdout
    Path(os.fsdecode(path)).write_bytes(b' \r\n\t\0')
    result = run(b'--lex', path)
    assert result.returncode == 1 and result.stdout == b'', result
    assert result.stderr == path + b'(2,2): lexical error (byte offset 4, length 1): \\0\n', result.stderr
    result = run(b'--lex', root + b'/not-there.cb')
    assert result.returncode == 2 and result.stdout == b'', result
    assert result.stderr == b'file not found: ' + root + b'/not-there.cb\n', result.stderr
    result = run(b'--lex', root + b'/\xff.cb')
    assert result.returncode == 2 and b'reason: invalid UTF-8\n' in result.stderr, result
    result = run(b'--lex', root)
    assert result.returncode == 2 and b'errno 21\n' in result.stderr, result
    result = run(b'--bogus')
    assert result.returncode == 2 and result.stderr == b'unknown option: --bogus\n', result
    result = run()
    assert result.returncode == 2 and result.stderr == b'missing argument: --lex, --check or --emit-llvm\n', result
print('PASS Linux self-host lexer CLI (Unicode, chunk boundaries, NUL, errno, flags)')
