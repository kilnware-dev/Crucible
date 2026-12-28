"""One-shot manifest compilation, including native prerequisite isolation."""
import json
import os
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process

compiler = Path(sys.argv[1]).resolve()

def path_text(path):
    return json.dumps(path.resolve().as_posix(), ensure_ascii=False)

def batch(root, operation, target, status):
    result = run_process([str(compiler), "--batch", operation, str(root / "cinnabar.yaml"), target],
                         cwd=root, timeout=30)
    assert result.returncode == status, (result.args, result.returncode, result.stdout, result.stderr)
    assert b"LSP endpoint:" not in result.stdout and b"crucible> " not in result.stdout, result.stdout
    return result

def output(root, name):
    return root / ".build/debug" / (name + (".exe" if os.name == "nt" else ""))

def manifest(root, targets):
    (root / "cinnabar.yaml").write_text('version: "2026.12"\ntargets:\n' + targets, encoding="utf-8")

with tempfile.TemporaryDirectory(prefix="crucible-batch-") as directory:
    root = Path(directory) / "workspace ü"
    root.mkdir()
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n')
    entry = root / "main.cb"
    entry.write_text("fn main(i32 argc, char** argv) -> i32 { return 7; }", encoding="utf-8")
    assert b"Build succeeded" in batch(root, "check", "app", 0).stdout
    assert not output(root, "app").exists(), "batch check must not emit the selected executable"
    assert b"Build succeeded" in batch(root, "build", "app", 0).stdout
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 7
    output(root, "app").unlink()
    entry.write_text("fn main(i32 argc, char** argv) -> i32 { return true; }", encoding="utf-8")
    assert b"error CAT1006:" in batch(root, "check", "app", 1).stdout
    assert not output(root, "app").exists()
    assert b"unknown target" in batch(root, "check", "missing", 2).stderr
    batch(root, "run", "app", 2)
    (root / "cinnabar.yaml").write_text("not a manifest!", encoding="utf-8")
    batch(root, "build", "app", 2)
    print("PASS one-shot build, check, exact selected diagnostics, argument/manifest failure")

with tempfile.TemporaryDirectory(prefix="crucible-batch-deps-") as directory:
    root = Path(directory)
    (root / "base.cb").write_text('module base { include "base_api.cb"; import "base_api.cb"; }', encoding="utf-8")
    (root / "base_api.cb").write_text("export fn base_value() -> i32 { return 6; }", encoding="utf-8")
    (root / "wrapper.cb").write_text('include <base>; module wrapper { include "wrapper_api.cb"; import "wrapper_api.cb"; }', encoding="utf-8")
    (root / "wrapper_api.cb").write_text("import <base>; export fn wrapped() -> i32 { return base_value() + 1; }", encoding="utf-8")
    (root / "main.cb").write_text("include <wrapper>; import <wrapper>; fn main(i32 argc, char** argv) -> i32 { return wrapped(); }", encoding="utf-8")
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n'
                   '  wrapper:\n    type: static\n    entry: wrapper.cb\n'
                   '  base:\n    type: static\n    entry: base.cb\n')
    batch(root, "check", "app", 0)
    assert not output(root, "app").exists()
    assert (root / ".build/debug/base.cbi").is_file()
    assert (root / ".build/debug/wrapper.cbi").is_file()
    batch(root, "build", "app", 0)
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 7

    # A prebuilt external descriptor transitively needs a local project target.
    # The local target's current source/configuration, not an external copy of
    # its old artifact, must satisfy that prerequisite.
    consumer = root / "consumer"
    consumer.mkdir()
    manifest(consumer, '  app:\n    type: executable\n    entry: ' + path_text(root / "main.cb") +
                       '\n    library-paths:\n      - ' + path_text(root / ".build/debug") +
                       '\n  base:\n    type: static\n    entry: ' + path_text(root / "base.cb") + '\n')
    batch(consumer, "build", "app", 0)
    assert (consumer / ".build/debug/base.cbi").is_file()
    assert run_process([str(output(consumer, "app"))], cwd=consumer, timeout=30).returncode == 7

    # Change an actual prerequisite into a semantic failure. Even if its code
    # and message match the expected rejection, the selected check returns 2.
    (root / "base_api.cb").write_text("export fn base_value() -> i32 { return true; }", encoding="utf-8")
    result = batch(root, "check", "app", 2)
    assert b"dependency build failed: base" in result.stderr
    assert b"error CAT1006:" in result.stdout
    assert not (root / ".build/debug/base.cbi").exists()
    result = batch(consumer, "check", "app", 2)
    assert b"dependency build failed: base" in result.stderr
    assert b"error CAT1006:" in result.stdout
    print("PASS local native prerequisites, external CBI dependency, dependency failure isolation")

with tempfile.TemporaryDirectory(prefix="crucible-batch-contract-") as directory:
    root = Path(directory)
    fixture = Path(__file__).resolve().parents[4] / "tests/11_modules/imports/circular_library_contract"
    manifest(root, '  app:\n    type: executable\n    entry: ' + path_text(fixture / "main.cb") + '\n'
                   '  a:\n    type: static\n    entry: ' + path_text(fixture / "a.cb") + '\n'
                   '  b:\n    type: interface\n    entry: ' + path_text(fixture / "b.cb") + '\n')
    batch(root, "build", "app", 0)
    assert (root / ".build/debug/a.cbi").is_file()
    assert not (root / ".build/debug/b.cbi").exists(), "source-only contract is not an implicit CBI artifact"
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 0
    batch(root, "build", "b", 0)
    assert (root / ".build/debug/b.cbi").is_file(), "explicit requested interface build must emit CBI"
    print("PASS source-only contract cycle and explicitly requested interface build")

with tempfile.TemporaryDirectory(prefix="crucible-batch-invalid-contract-") as directory:
    root = Path(directory)
    (root / "contract.cb").write_text('module contract { include "api.cb"; import "api.cb"; }', encoding="utf-8")
    (root / "api.cb").write_text("export fn wrong() -> i32 { return true; }", encoding="utf-8")
    (root / "main.cb").write_text("include <contract>; import <contract>; fn main(i32 argc, char** argv) -> i32 { return 0; }", encoding="utf-8")
    manifest(root, '  app:\n    type: executable\n    entry: main.cb\n'
                   '  contract:\n    type: interface\n    entry: contract.cb\n')
    result = batch(root, "check", "app", 2)
    assert b"dependency check failed: contract" in result.stderr
    assert b"error CAT1006:" in result.stdout
    assert not (root / ".build/debug/contract.cbi").exists()
    print("PASS source-only dependency diagnostics remain distinct from selected diagnostics")

with tempfile.TemporaryDirectory(prefix="crucible-batch-frontend-") as directory:
    root = Path(directory)
    (root / "foreign.c").write_text("int answer(void) { return 7; }", encoding="utf-8")
    (root / "main.cb").write_text('include "foreign.c"; extern "C" fn answer() -> i32; fn main(i32 argc, char** argv) -> i32 { return answer(); }', encoding="utf-8")
    (root / "cinnabar.yaml").write_text('version: "2026.12"\nfrontends:\n  .c: ' +
        ('cl' if os.name == "nt" else 'cc') + '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    result = batch(root, "build", "app", 1)
    assert b"external frontend not authorized" in result.stdout
    assert not output(root, "app").exists()
    print("PASS one-shot frontend trust remains disabled")

# Debug information is independent of optimization and opt-in per profile.
with tempfile.TemporaryDirectory(prefix="crucible-batch-debug-") as directory:
    import hashlib
    root = Path(directory)
    source = (
        'concept Absent { typename test_environment::NeverPresent; }\r\n'
        'meta if (!Absent) { include "helper.cb"; import "helper.cb"; } else { include "missing.cb"; }\r\n'
        'fn main(i32 argc, char** argv) -> i32 {\r\n'
        '    // Unicode: ä\r\n'
        '    i32 value = helper(argc);\r\n'
        '    return value;\r\n'
        '}\r\n'
    ).encode("utf-8")
    helper = b"export fn helper(i32 n) -> i32 {\n    return n + 4;\n}\n"
    (root / "main.cb").write_bytes(source)
    (root / "helper.cb").write_bytes(helper)
    targets = 'targets:\n  app:\n    type: executable\n    entry: main.cb\n  ir:\n    type: llvm-ir\n    entry: main.cb\n'
    for optimization in ("O0", "O2"):
        for setting in (True, False, None):
            profile = 'profiles:\n  debug:\n    optimization: ' + optimization + '\n'
            if setting is not None:
                profile += '    debug: ' + str(setting).lower() + '\n'
            (root / "cinnabar.yaml").write_text('version: "2026.12"\n' + profile + targets, encoding="utf-8")
            batch(root, "build", "ir", 0)
            ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
            assert ("DICompileUnit" in ir) == bool(setting), ir
            if setting:
                assert ('emissionKind: FullDebug' if optimization == 'O0' else 'emissionKind: LineTablesOnly') in ir
                assert 'filename: "main.cb"' in ir and 'filename: "helper.cb"' in ir
                assert hashlib.md5(source).hexdigest() in ir and hashlib.md5(helper).hexdigest() in ir
                assert 'DILocation(line: 5,' in ir and 'DILocation(line: 2,' in ir, ir
            batch(root, "build", "app", 0)
            assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 5
            if os.name == "nt" and setting:
                assert (root / ".build/debug/app.exe.pdb").is_file()
    for setting in ("debug: maybe", "debug: true\n    debug: false"):
        (root / "cinnabar.yaml").write_text('version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n    ' + setting + '\n' + targets, encoding="utf-8")
        result = batch(root, "build", "app", 2)
        assert b"Boolean debug" in result.stderr, result.stderr
    print("PASS opt-in line tables, captured raw checksums, CRLF/Unicode/meta offsets and unchanged execution")

# Compiler-generated cleanup spans may refer to a field declaration in a
# different file. Keep verifier-required locations without false step lines.
with tempfile.TemporaryDirectory(prefix="crucible-batch-debug-cleanup-") as directory:
    import re
    root = Path(directory)
    (root / "failure.cb").write_text(
        'mut i32 destructed = 0;\n'
        'class resource { fn ~resource() { destructed += 1; } }\n'
        'export class failure { resource member; }\n'
        'export fn fail() -> void ! failure { raise failure(); }\n'
        'export fn count() -> i32 { return destructed; }\n', encoding="utf-8")
    (root / "main.cb").write_text(
        'include "failure.cb";\nimport "failure.cb";\n'
        'fn check_failure() -> i32 {\n'
        '    fail() ?? {\n'
        '        case failure error: return 0;\n'
        '        default: return 1;\n'
        '    };\n    return 2;\n}\n'
        'fn main(i32 argc, char** argv) -> i32 {\n'
        '    if (check_failure() != 0 || count() != 1) { return 3; }\n'
        '    return 0;\n}\n', encoding="utf-8")
    portable = Path(__file__).resolve().parents[4] / "tests/15_library/io/portable_file.cb"
    (root / "portable.cb").write_bytes(portable.read_bytes())
    platform_type = "Windows" if os.name == "nt" else "Linux"
    targets = ('platforms:\n  host:\n    triple: host\n    types:\n      - std::platform::' + platform_type + '\n'
               'targets:\n  app:\n    type: executable\n    entry: main.cb\n'
               '  ir:\n    type: llvm-ir\n    entry: main.cb\n'
               '  portable:\n    type: executable\n    entry: portable.cb\n')
    for optimization in ("O0", "O2"):
        profile = 'profiles:\n  debug:\n    optimization: ' + optimization + '\n    debug: true\n'
        (root / "cinnabar.yaml").write_text('version: "2026.12"\n' + profile + targets, encoding="utf-8")
        batch(root, "build", "ir", 0)
        ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
        assert "DICompileUnit" in ir, ir
        if optimization == "O0":
            implicit = set(re.findall(r'^!(\d+) = !DILocation\(line: 0,.*isImplicitCode: true\)', ir, re.M))
            calls = re.findall(r'call void @"resource::~resource[^"\n]+"\([^\n]*!dbg !(\d+)', ir)
            assert implicit.intersection(calls), ir
            explicit = set(re.findall(r'^!(\d+) = !DILocation\(line: 4,', ir, re.M))
            failure_calls = re.findall(r'call [^\n]*@"?fail\([^\n]*!dbg !(\d+)', ir)
            assert explicit.intersection(failure_calls), ir
        batch(root, "build", "app", 0)
        assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 0
        batch(root, "build", "portable", 0)
        assert run_process([str(output(root, "portable"))], cwd=root, timeout=30).returncode == 0
        if os.name == "nt":
            assert (root / ".build/debug/app.exe.pdb").is_file()
            assert (root / ".build/debug/portable.exe.pdb").is_file()
    print("PASS cross-file implicit cleanup locations and portable file debug execution")

# A local's stack location begins only after construction and ends with its identity.
# The same-spelled nested declaration is a different object, even across calls.
with tempfile.TemporaryDirectory(prefix="crucible-batch-debug-variables-") as directory:
    import re
    import shutil
    import platform
    root = Path(directory)
    source = """fn identity(i32 number) -> i32 {
    return number;
}
fn main(i32 argc, char** argv) -> i32 {
    i32 changing = identity(argc);
    i32 excluded = identity(argc);
    discard $excluded;
    i32 alias_source = identity(argc);
    mut i32& alias = alias_source;
    alias = 5;
    {
        i32 changing = identity(argc + 1);
        discard identity(changing);
        changing = identity(changing + 2);
        discard identity(changing);
    }
    changing = identity(changing + 4);
    discard identity(changing);
    return changing;
}
"""
    (root / "main.cb").write_text(source, encoding="utf-8")
    targets = 'targets:\n  app:\n    type: executable\n    entry: main.cb\n  ir:\n    type: llvm-ir\n    entry: main.cb\n'
    def profile(optimization, debug):
        return 'version: "2026.12"\nprofiles:\n  debug:\n    optimization: ' + optimization + '\n    debug: ' + str(debug).lower() + '\n'
    def build_debug(optimization, debug):
        (root / "cinnabar.yaml").write_text(profile(optimization, debug) + targets, encoding="utf-8")
        batch(root, "build", "ir", 0)
        batch(root, "build", "app", 0)
        assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 5
        return (root / ".build/debug/ir.ll").read_text(encoding="utf-8")

    ir = build_debug("O0", False)
    assert "DILocalVariable" not in ir and "DICompileUnit" not in ir
    ir = build_debug("O2", True)
    assert "DILocalVariable" not in ir and "emissionKind: LineTablesOnly" in ir
    ir = build_debug("O0", True)
    changing = re.findall(r'!(\d+) = distinct !DILocalVariable\(name: "changing", scope: !(\d+), [^\n]*', ir)
    assert len(changing) == 2 and changing[0][1] != changing[1][1], ir
    assert 'DILocalVariable(name: "number", arg: 1,' in ir
    assert 'DILocalVariable(name: "argc", arg: 1,' in ir
    assert 'DILexicalBlock(' in ir
    assert 'DIBasicType(name: "i32", size: 32, encoding: DW_ATE_signed)' in ir
    for name in ("excluded", "alias_source", "alias", "argv"):
        assert f'DILocalVariable(name: "{name}"' not in ir, ir
    for record, _ in changing:
        assert len(re.findall(r'#dbg_value\(ptr %[^,]+, !' + record + r', !DIExpression\(DW_OP_deref\)', ir)) == 1, ir
        assert '#dbg_value(ptr undef, !' + record + ', !DIExpression(DW_OP_deref)' in ir, ir
    assert "dbg_declare" not in ir

    def inspect(arguments):
        result = run_process(arguments, cwd=root, timeout=30)
        assert result.returncode == 0, (result.args, result.stdout, result.stderr)
        return result.stdout.decode("utf-8", errors="replace")

    # Native symbol checks are additionally exercised whenever LLVM extraction
    # tools are installed. Compare each range to actual stack store instructions,
    # not just the intermediate metadata.
    dwarfdump = shutil.which("llvm-dwarfdump")
    objdump = shutil.which("llvm-objdump")
    def instructions(artifact):
        return [(int(address, 16), text) for address, text in
                re.findall(r'^\s*([0-9a-f]+):\s+([^\n]+)$',
                    inspect([objdump, "-d", "--no-show-raw-insn", str(artifact)]), re.MULTILINE)]
    def verify_ranges(ranges, rows, base):
        assert len(ranges) == 2 and ranges[0][2] != ranges[1][2], ranges
        outer, inner = sorted(ranges)
        assert outer[0] < inner[0] < inner[1] < outer[1], ranges
        for start, end, offset in (outer, inner):
            destination = f"0x{offset:x}(%rsp)"
            stores = [index for index, (address, text) in enumerate(rows[:-1])
                      if re.search(r'movl\s+%eax,\s*' + re.escape(destination) + r'$', text)]
            assert len(stores) == 2, (destination, rows)
            # First location address is immediately after initialization.
            assert rows[stores[0] + 1][0] - base == start, (ranges, rows)
            # Later assignment uses the very same stack slot while live.
            assert start < rows[stores[1]][0] - base < end, (ranges, rows)
        # Inner location dies at the first access to the outer object after its scope.
        outer_address = f"0x{outer[2]:x}(%rsp)"
        assert next(address - base for address, text in rows
                    if address - base >= inner[0] and outer_address in text) == inner[1], (ranges, rows)

    if dwarfdump and objdump and sys.platform.startswith("linux") and platform.machine() == "x86_64":
        artifact = output(root, "app")
        inspect([dwarfdump, "--verify", str(artifact)])
        dwarf = inspect([dwarfdump, "--debug-info", "--debug-loc", str(artifact)])
        assert "DW_TAG_lexical_block" in dwarf
        variables = re.findall(r'DW_TAG_variable\n(.*?)(?=^0x|\Z)', dwarf, re.MULTILINE | re.DOTALL)
        ranges = []
        for variable in variables:
            if 'DW_AT_name\t("changing")' not in variable:
                continue
            match = re.search(r'\[(0x[0-9a-f]+), (0x[0-9a-f]+)\): DW_OP_breg7 RSP\+(\d+)', variable)
            assert match, variable
            start, end, offset = match.groups()
            ranges.append((int(start, 16), int(end, 16), int(offset)))
        verify_ranges(ranges, instructions(artifact), 0)
        print("PASS native ELF lexical variable stack ranges")

    pdbutil = shutil.which("llvm-pdbutil")
    lld_link = shutil.which("lld-link")
    if pdbutil and lld_link and objdump:
        # Host-only linker driver is not used for cross-target linking: generate
        # actual COFF object, link it directly with LLD and inspect its PDB.
        (root / "cinnabar.yaml").write_text(profile("O0", True) +
            "defaults:\n  platform: win\nplatforms:\n  win:\n    triple: x86_64-pc-windows-msvc\n"
            "targets:\n  obj:\n    type: object\n    entry: main.cb\n", encoding="utf-8")
        batch(root, "build", "obj", 0)
        inspect([lld_link, "/debug:full", "/pdb:witness.exe.pdb", "/pdbaltpath:%_PDB%", "/entry:main",
                 "/nodefaultlib", "/subsystem:console", "/out:witness.exe", str(root / ".build/debug/win/obj.obj")])
        pdb = inspect([pdbutil, "dump", "-symbols", "-l", str(root / "witness.exe.pdb")])
        assert "S_BLOCK32" in pdb and "S_LOCAL" in pdb and "optimized away" not in pdb
        ranges = [(int(start), int(start) + int(length), int(offset))
                  for offset, start, length in re.findall(
                      r'S_LOCAL[^\n]*`changing`\n[^\n]+\n[^\n]*S_DEFRANGE_FRAMEPOINTER_REL[^\n]*\n'
                      r'\s*offset = (\d+), range = \[0001:(\d+),\+(\d+)\)', pdb)]
        rows = instructions(root / "witness.exe")
        verify_ranges(ranges, rows, rows[0][0])
        print("PASS native COFF/PDB lexical variable stack ranges")
    print("PASS scalar source identities, exclusion, lexical scope and opt-in debug")

    # Type encodings must describe the actual native storage width, including
    # pointer-sized integers and bool's allocated byte, not an arbitrary i32.
    # A pointer escape and a CFG local remain unsupported, rather than stale.
    import struct
    scalar_source = """fn scalar(i32 seed) -> i32 {
    i08 s8 = (i08)seed;
    i16 s16 = (i16)seed;
    i32 s32 = seed;
    i64 s64 = (i64)seed;
    u08 u8 = (u08)seed;
    u16 w16 = (u16)seed;
    u32 w32 = (u32)seed;
    u64 w64 = (u64)seed;
    ptrdiff delta = (ptrdiff)seed;
    usize size = (usize)seed;
    f32 single = (f32)seed;
    f64 wide = (f64)seed;
    bool truth = seed > 0;
    discard s8;
    discard s16;
    discard s32;
    discard s64;
    discard u8;
    discard w16;
    discard w32;
    discard w64;
    discard delta;
    discard size;
    discard single;
    discard wide;
    discard truth;
    return seed;
}
fn escaping(i32 incoming) -> i32 {
    i32 escaped = incoming;
    i32* address = &escaped;
    return *address;
}
fn branching(i32 brancharg) -> i32 {
    i32 branched = brancharg;
    if (branched > 0) { return branched; }
    return 0;
}
fn siblings(i32 sibling_arg) -> i32 {
    { i32 same = sibling_arg; discard same; } { i32 same = sibling_arg + 1; discard same; }
    return sibling_arg;
}
fn main(i32 argc, char** argv) -> i32 {
    discard scalar(argc);
    discard siblings(argc);
    return branching(escaping(argc));
}
"""
    (root / "main.cb").write_text(scalar_source, encoding="utf-8")
    (root / "cinnabar.yaml").write_text(profile("O0", True) + targets, encoding="utf-8")
    batch(root, "build", "ir", 0)
    batch(root, "build", "app", 0)
    assert run_process([str(output(root, "app"))], cwd=root, timeout=30).returncode == 1
    ir = (root / ".build/debug/ir.ll").read_text(encoding="utf-8")
    pointer_bits = struct.calcsize("P") * 8
    types = [
        ("s8", "i08", 8, "signed", "0010"), ("s16", "i16", 16, "signed", "0011"),
        ("s32", "i32", 32, "signed", "0074"), ("s64", "i64", 64, "signed", "0013"),
        ("u8", "u08", 8, "unsigned", "0020"), ("w16", "u16", 16, "unsigned", "0021"),
        ("w32", "u32", 32, "unsigned", "0075"), ("w64", "u64", 64, "unsigned", "0023"),
        ("delta", "ptrdiff", pointer_bits, "signed", "0013"), ("size", "usize", pointer_bits, "unsigned", "0023"),
        ("single", "f32", 32, "float", "0040"), ("wide", "f64", 64, "float", "0041"),
        ("truth", "bool", 8, "boolean", "0030"),
    ]
    for name, type_name, bits, encoding, _ in types:
        match = re.search(r'DILocalVariable\(name: "' + name + r'",[^\n]*type: !(\d+)\)', ir)
        assert match, ir
        assert (f'!{match.group(1)} = !DIBasicType(name: "{type_name}", size: {bits}, '
                f'encoding: DW_ATE_{encoding})') in ir, ir
    same = re.findall(r'!(\d+) = distinct !DILocalVariable\(name: "same", scope: !(\d+), [^\n]*', ir)
    assert len(same) == 2 and same[0][1] != same[1][1], ir
    for name in ("escaped", "address", "brancharg", "branched"):
        assert f'DILocalVariable(name: "{name}"' not in ir, ir
    if dwarfdump and sys.platform.startswith("linux"):
        artifact = output(root, "app")
        inspect([dwarfdump, "--verify", str(artifact)])
        dwarf = inspect([dwarfdump, "--debug-info", str(artifact)])
        for _, name, bits, encoding, _ in types:
            assert re.search(r'DW_TAG_base_type\n[^\n]*DW_AT_name\s+\("' + name +
                             r'"\)\n[^\n]*DW_AT_encoding\s+\(DW_ATE_' + encoding +
                             r'\)\n[^\n]*DW_AT_byte_size\s+\(0x' + f'{bits // 8:02x}' + r'\)', dwarf), dwarf
        print("PASS native ELF scalar signedness and widths")

    clang = shutil.which("clang")
    if pdbutil and lld_link and clang:
        (root / "cinnabar.yaml").write_text(profile("O0", True) +
            "defaults:\n  platform: win\nplatforms:\n  win:\n    triple: x86_64-pc-windows-msvc\n"
            "targets:\n  obj:\n    type: object\n    entry: main.cb\n", encoding="utf-8")
        batch(root, "build", "obj", 0)
        # COFF floating-point code references the CRT marker. Supply just the
        # marker to inspect a real cross-linked PDB; the image is not executed.
        (root / "fltused.c").write_text("int _fltused = 0;\n", encoding="utf-8")
        inspect([clang, "--target=x86_64-pc-windows-msvc", "-c", "fltused.c", "-o", "fltused.obj"])
        inspect([lld_link, "/debug:full", "/pdb:types.exe.pdb", "/pdbaltpath:%_PDB%", "/entry:main",
                 "/nodefaultlib", "/subsystem:console", "/out:types.exe",
                 str(root / ".build/debug/win/obj.obj"), "fltused.obj"])
        pdb = inspect([pdbutil, "dump", "-symbols", str(root / "types.exe.pdb")])
        for name, _, _, _, code in types:
            assert re.search(r'S_LOCAL[^\n]*`' + name + r'`\n\s*type=0x' + code +
                             r'[^\n]*\n[^\n]*S_DEFRANGE_FRAMEPOINTER_REL', pdb), pdb
        for name in ("escaped", "address", "brancharg", "branched"):
            assert not re.search(r'S_LOCAL[^\n]*`' + name + r'`', pdb), pdb
        print("PASS native COFF/PDB scalar primitive types and conservative omissions")
