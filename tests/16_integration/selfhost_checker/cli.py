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
    abstract_source = (fixtures / "abstract_contract.cb").read_bytes()
    write("abstract_contract.cb", abstract_source)
    expected_abstract = diagnostic("abstract_contract.cb", abstract_source, abstract_source.index(b"abstract class"), len(abstract_source[abstract_source.index(b"abstract class"):abstract_source.index(b"\n\nextern")]),
                                   "unsupported semantics", b"outside native checker subset: abstract contract requires verifier-only lowering")
    run("--check", "abstract_contract.cb", expected=3, stderr=expected_abstract)
    run("--emit-llvm", "abstract_contract.cb", expected=3, stderr=expected_abstract)
    memory_source = (fixtures / "abstract_memory.cb").read_bytes()
    write("abstract_memory.cb", memory_source)
    run("--check", "abstract_memory.cb")
    emitted_memory = subprocess.run([executable, "--emit-llvm", "abstract_memory.cb"], cwd=root,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
    assert emitted_memory.returncode == 0 and not emitted_memory.stderr
    assert b"declare ptr @malloc(" in emitted_memory.stdout and b"declare void @free(ptr)" in emitted_memory.stdout
    assert b"define ptr @malloc" not in emitted_memory.stdout
    prefix = memory_source[:memory_source.index(b"fn main")]
    cases = (
        (b"mut void* ptr = malloc(0); free(ptr); return 42;", 0),
        (b"free(nullptr); return 42;", 0),
        (b"mut void* ptr = malloc(1); if (ptr == nullptr) { return 0; } free(ptr); return 42;", 0),
        (b"mut void* ptr = malloc(1); mut void* alias = ptr; free(ptr); free(alias); return 42;", 1),
        (b"mut void* ptr = malloc(1); return 42;", 1),
        (b"mut void* ptr = malloc(1); mut void* second = malloc(2); free(ptr); free(second); return 42;", 0),
    )
    for body, expected in cases:
        write("memory-case.cb", prefix + b"fn main(i32 argc, char** argv) -> i32 { " + body + b" }")
        outcome = subprocess.run([executable, "--check", "memory-case.cb"], cwd=root, capture_output=True, timeout=30)
        assert outcome.returncode == expected, (body, outcome)
    # Repeated successful/failed allocations must not multiply historical
    # paths after their resources and values are no longer relevant.
    sequential = b"".join(f"mut void* ptr{index} = malloc(1); free(ptr{index}); ".encode()
                          for index in range(1000))
    write("many-memory-effects.cb", prefix + b"fn main(i32 argc, char** argv) -> i32 { " + sequential + b"return 42; }")
    run("--check", "many-memory-effects.cb")
    # Keep one retired pointer reachable across the same joins. The checker
    # must preserve the branch on which it is dangling.
    stale = b"mut void* stale = malloc(1); free(stale); " + b"".join(
        f"mut void* ptr{index} = malloc(1); free(ptr{index}); ".encode() for index in range(25)) + b"free(stale); return 42;"
    write("retained-stale.cb", prefix + b"fn main(i32 argc, char** argv) -> i32 { " + stale + b" }")
    retained = subprocess.run([executable, "--check", "retained-stale.cb"], cwd=root, capture_output=True, timeout=30)
    assert retained.returncode == 1 and b"invalid abstract memory transition" in retained.stderr, retained
    wrappers = b"fn acquire(usize size) -> mut void* { return malloc(size); } fn release(mut void* ptr) { free(ptr); } "
    wrapped_pairs = b"".join(f"mut void* ptr{index} = acquire(1); release(ptr{index}); ".encode() for index in range(1000))
    write("many-wrapped-memory-effects.cb", prefix + wrappers + b"fn main(i32 argc, char** argv) -> i32 { " + wrapped_pairs + b"return 42; }")
    run("--check", "many-wrapped-memory-effects.cb")
    for body, expected in (
        (b"mut void* ptr; ptr = acquire(1); release(ptr); return 42;", 0),
        (b"mut void* ptr = acquire(1); release(ptr); release(ptr); return 42;", 1),
        (b"mut void* ptr = acquire(1); return 42;", 1),
    ):
        write("wrapped-memory.cb", prefix + wrappers + b"fn main(i32 argc, char** argv) -> i32 { " + body + b" }")
        outcome = subprocess.run([executable, "--check", "wrapped-memory.cb"], cwd=root, capture_output=True, timeout=30)
        assert outcome.returncode == expected, (body, outcome)
    renamed = memory_source.replace(b"malloc", b"acquire_backing").replace(b"free", b"release_backing")
    write("renamed-memory.cb", renamed)
    run("--check", "renamed-memory.cb")
    wrong_space = memory_source.replace(b"abstract #memory memory;", b"abstract #memory memory; abstract #memory other;").replace(b"memory -= ptr;", b"other -= ptr;")
    write("wrong-space.cb", wrong_space)
    wrong = subprocess.run([executable, "--check", "wrong-space.cb"], cwd=root, capture_output=True, timeout=30)
    assert wrong.returncode == 1 and b"invalid abstract memory transition" in wrong.stderr, wrong
    unguarded = memory_source.replace(b"    if (ptr == nullptr) {\n        return ptr;\n    }\n", b"")
    write("unguarded-memory.cb", unguarded)
    unsafe = subprocess.run([executable, "--check", "unguarded-memory.cb"], cwd=root, capture_output=True, timeout=30)
    assert unsafe.returncode == 1 and b"invalid abstract memory transition" in unsafe.stderr, unsafe
    bad_memory = memory_source.replace(b"{ ptr, size }", b"{ ptr, false }")
    write("bad-memory.cb", bad_memory)
    run("--check", "bad-memory.cb", expected=1,
        stderr=diagnostic("bad-memory.cb", bad_memory, bad_memory.index(b"false"), 5,
                          "semantic error", b"type mismatch; expected usize, got bool"))
    handle_source = (fixtures / "abstract_handle.cb").read_bytes()
    write("abstract_handle.cb", handle_source)
    run("--check", "abstract_handle.cb")
    handle_prefix = handle_source[:handle_source.index(b"fn main")]
    first = b"File file = tmpfile(); if (file == nullptr) { return 0; } "
    close = b"i32 result = fclose(file); if (result != 0) { return 0; } "
    second = b"File second = tmpfile(); if (second == nullptr) { return 0; } "
    handle_cases = (
        (handle_prefix, first + b"File alias = file; " + close + b"return fclose(alias);", 1, b"abstract field fact established here"),
        (handle_prefix.replace(b"file.open = true;", b""), first + close + b"return 42;", 1, b"File is not open"),
        (handle_prefix, first + second + close + b"return 42;", 1, b"File is not open"),
        (handle_prefix, first + second + b"if (file == second) { return 0; } " + close + b"return fclose(second);", 0, b""),
        (handle_prefix, first + b"if (file.open) { return 1; } return 0;", 3, b"verifier-only lowering"),
        (handle_prefix + b"class Other_T; using Other = Other_T*; extern \"C\" abstract fn other() -> Other { return other(); } ",
         b"Other file = other(); return fclose(file);", 1, b"type mismatch"),
        (handle_prefix + b"using Other = File_T*; abstract class Other { bool open; } ", b"return 0;", 1, b"duplicate"),
    )
    for declarations, body, expected, message in handle_cases:
        write("handle-case.cb", declarations + b"fn main(i32 argc, char** argv) -> i32 { " + body + b" }")
        outcome = subprocess.run([executable, "--check", "handle-case.cb"], cwd=root, capture_output=True, timeout=30)
        assert outcome.returncode == expected and message in outcome.stderr, (body, outcome)
    write("namespaces.cb", (fixtures / "namespaces.cb").read_bytes())
    run("--check", "namespaces.cb")
    write("overloads.cb", (fixtures / "overloads.cb").read_bytes())
    run("--check", "overloads.cb")
    overload_errors = (
        (b"fn f(i16 x) -> i32 { return 1; } fn f(i32 x) -> i32 { return 2; } fn main(i32 argc, char** argv) -> i32 { return f(1); }", b"f(1)", b"call is ambiguous between visible overloads"),
        (b"fn f(i16 x) -> i32 { return 1; } fn f(bool x) -> i32 { return 2; } fn main(i32 argc, char** argv) -> i32 { return f(argc); }", b"f(argc)", b"no visible overload matches these arguments"),
        (b"fn f(i16 x) -> i32 { return 1; } fn f(i32 x, i32 y) -> i32 { return 2; } fn main(i32 argc, char** argv) -> i32 { return f(); }", b"f()", b"wrong argument count"),
    )
    for source, marker, detail in overload_errors:
        write("overload-error.cb", source)
        run("--check", "overload-error.cb", expected=1,
            stderr=diagnostic("overload-error.cb", source, source.index(marker), len(marker), "semantic error", detail))
    write("prototypes.cb", (fixtures / "prototypes.cb").read_bytes())
    run("--check", "prototypes.cb")
    source = b"fn f(i32 x) -> i32; fn main(i32 argc, char** argv) -> i32 { return f(argc); }"
    write("missing-definition.cb", source)
    marker = source.index(b"f(argc)")
    run("--check", "missing-definition.cb", expected=1,
        stderr=diagnostic("missing-definition.cb", source, marker, 7, "semantic error", b"selected declaration has no visible definition"))
    # Grow both the name index and the function arena well past their
    # initial capacities. A name-group chain must retain the original
    # stable function IDs even across many intervening declarations.
    groups = ''.join(f'namespace n{index} {{ fn pick(i32 x) -> i32 {{ return 1; }} '
                     f'fn pick(i16 x) -> i32 {{ return 2; }} }}\n'
                     f'fn distinct{index}() -> i32 {{ return 3; }}\n' for index in range(128))
    groups += ('fn main(i32 argc, char** argv) -> i32 { i32 wide = 1; i16 narrow = 1; '
               'return n0::pick(wide) + n127::pick(narrow) + distinct0() + distinct127(); }')
    write("overload-index.cb", groups.encode())
    run("--check", "overload-index.cb")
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
        stdout=(b"32 5000 2 0 fn\n2 5003 4 1 main\n134 5007 1 0 (\n"
                b"135 5008 1 0 )\n132 5010 1 0 {\n133 5011 1 0 }\n0 5013 0 0 \n"))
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
