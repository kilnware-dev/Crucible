"""Run the actual self-hosted compiler, built from the root cinnabar.yaml."""
from pathlib import Path
import subprocess
import sys
import tempfile

executable = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parent / "fixtures"
missing_mode = b"missing argument: --lex, --check, --emit-llvm or --emit-object\n"


def diagnostic(path, source, offset, length, category, detail):
    prefix = source[:offset]
    line = prefix.count(b"\n") + 1
    line_prefix = prefix.rsplit(b"\n", 1)[-1]
    column = 1 + sum(byte & 0xC0 != 0x80 for byte in line_prefix)
    return (path.encode() + f"({line},{column}): {category} (byte offset {offset}, length {length}): ".encode()
            + detail + b"\n")


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)

    def run(*args, expected=0, stderr=b"", stdout=b""):
        outcome = subprocess.run([executable, *args], cwd=root,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        assert outcome.returncode == expected, outcome
        assert outcome.stdout == stdout, outcome
        assert outcome.stderr == stderr, outcome
        return outcome

    def write(path, source):
        (root / path).write_bytes(source)

    ordinary = (fixtures / "ordinary.cb").read_bytes()
    mismatch = (fixtures / "type_mismatch.cb").read_bytes()
    write("ordinary.cb", ordinary)
    write("type_mismatch.cb", mismatch)
    run("--check", "ordinary.cb")
    run("--check", "--", "ordinary.cb")
    write("namespaces.cb", (fixtures / "namespaces.cb").read_bytes())
    run("--check", "namespaces.cb")
    source = (b"namespace A { namespace B { fn value() -> i32 { return 1; } } "
              b"namespace C { fn read() -> i32 { return value(); } } } "
              b"fn main(i32 argc, char** argv) -> i32 { return A::C::read(); }")
    write("sibling.cb", source)
    marker = source.index(b"return value();") + len(b"return ")
    run("--check", "sibling.cb", expected=1,
        stderr=diagnostic("sibling.cb", source, marker, 5, "semantic error", b"unknown identifier"))
    marker = mismatch.index(b"return value;") + len(b"return ")
    run("--check", "type_mismatch.cb", expected=1,
        stderr=diagnostic("type_mismatch.cb", mismatch, marker, 5, "semantic error",
                          b"type mismatch; expected i32, got i16"))

    # Independent byte, line and UTF-8 code-point column calculations.
    source = b"// \xc3\xa4\r\n" + mismatch.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")
    write("crlf.cb", source)
    marker = source.index(b"return value;") + len(b"return ")
    run("--check", "crlf.cb", expected=1,
        stderr=diagnostic("crlf.cb", source, marker, 5, "semantic error",
                          b"type mismatch; expected i32, got i16"))

    lead = b"fn main(i32 argc, char** argv) -> i32 { "
    source = lead + b"return 0 }"
    write("syntax.cb", source)
    run("--check", "syntax.cb", expected=1,
        stderr=diagnostic("syntax.cb", source, len(source) - 1, 1, "syntax error",
                          b"unexpected token; expected ';'; got }"))
    source = lead + b"return 0; "
    write("eof.cb", source)
    run("--check", "eof.cb", expected=1,
        stderr=diagnostic("eof.cb", source, len(source), 0, "syntax error",
                          b"unexpected end of file; expected '}'"))

    source = b"class Marker {}"
    write("omitted.cb", source)
    run("--check", "omitted.cb", expected=3,
        stderr=diagnostic("omitted.cb", source, 0, 5, "unsupported syntax",
                          b"outside native checker subset; token: class"))
    source = lead + b"f32 value; return 0; }"
    write("type.cb", source)
    run("--check", "type.cb", expected=3,
        stderr=diagnostic("type.cb", source, len(lead), 3, "unsupported semantics",
                          b"outside native checker subset: this type form"))

    # An explicit parser resource failure is neither a validity judgment nor
    # a recognized unsupported construct; semantic depth is a subset boundary.
    write("deep.cb", lead + b"return " + b"(" * 200 + b"argc" + b")" * 200 + b"; }")
    outcome = subprocess.run([executable, "--check", "deep.cb"], cwd=root,
                             capture_output=True, timeout=30)
    assert outcome.returncode == 2 and outcome.stdout == b"", outcome
    assert b": resource limit " in outcome.stderr and b"native parser nesting limit exceeded\n" in outcome.stderr, outcome
    write("deep.cb", lead + b"return argc" + b" + 1" * 200 + b"; }")
    outcome = subprocess.run([executable, "--check", "deep.cb"], cwd=root,
                             capture_output=True, timeout=30)
    assert outcome.returncode == 3 and outcome.stdout == b"", outcome
    assert b": unsupported semantics " in outcome.stderr, outcome

    # Legacy lexer byte output and its diagnostic format remain identical.
    write("lex.cb", b" " * 5000 + b"fn main() {}\n")
    run("--lex", "lex.cb",
        stdout=(b"32 5000 2 0 fn\n2 5003 4 1 main\n133 5007 1 0 (\n"
                b"134 5008 1 0 )\n131 5010 1 0 {\n132 5011 1 0 }\n0 5013 0 0 \n"))
    write("lex.cb", b" \r\n\t\0")
    lexical = b"lex.cb(2,2): lexical error (byte offset 4, length 1): \\0\n"
    run("--lex", "lex.cb", expected=1, stderr=lexical)
    run("--check", "lex.cb", expected=1, stderr=lexical)

    run(expected=2, stderr=missing_mode)
    run("--", expected=2, stderr=missing_mode)
    run("ordinary.cb", expected=2, stderr=missing_mode)
    run("--lex", "--check", "ordinary.cb", expected=2,
        stderr=b"conflicting options: --lex and --check\n")
    run("--check", expected=2, stderr=b"missing argument: source\n")
    run("--lex", expected=2, stderr=b"missing argument: source\n")
    run("--check", "--check", "ordinary.cb", expected=2, stderr=b"duplicate option: --check\n")
    run("--bogus", expected=2, stderr=b"unknown option: --bogus\n")
    run("--check", "not-there.cb", expected=2, stderr=b"file not found: not-there.cb\n")

print("PASS native selfhost CLI (check, diagnostic spans, unsupported, existing lex, modes)")
