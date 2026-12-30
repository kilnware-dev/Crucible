"""Proof-enabled generated immutable storage, without trusting arbitrary foreign state."""
import json
import os
import pathlib
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process

compiler = pathlib.Path(sys.argv[1]).resolve()
fixture = pathlib.Path(__file__).with_name("generator_object.c").read_text()

with tempfile.TemporaryDirectory(prefix="crucible-generated-storage-") as temp:
    root = pathlib.Path(temp)
    tool = root / ("generator.exe" if os.name == "nt" else "generator")
    main = root / "main.cb"
    payload = root / "payload.blob"
    payload.write_text("7")
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\ninterface-generators:\n  .blob: ' +
        json.dumps(tool.as_posix()) + '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    good = ('include "payload.blob"; import "payload.blob"; '
            'fn main(i32 argc, char** argv) -> i32 { '
            'if (bytes[0] != 7 || bytes[1] != 0 || bytes[2] != 255) { return 1; } return 0; }')

    def make_generator(src):
        path = root / "generator.c"
        path.write_text(src)
        args = (["cl", "/nologo", "/TC", str(path), "/Fo" + str(root / "generator.obj"), "/Fe" + str(tool)]
                if os.name == "nt" else ["cc", str(path), "-o", str(tool)])
        result = run_process(args, cwd=root, capture_output=True, timeout=30)
        assert result.returncode == 0, (result.stdout, result.stderr)

    def invoke(operation, expected, diagnostic=None):
        result = run_process([str(compiler), "--batch", operation, str(root / "cinnabar.yaml"), "app"],
                             cwd=root, capture_output=True, timeout=90)
        output = result.stdout + result.stderr
        assert result.returncode == expected, output
        if diagnostic:
            assert diagnostic in output, output

    make_generator(fixture)
    main.write_text(good)
    invoke("build", 0)
    invoke("check", 0)
    invoke("build", 0)
    app = root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")
    assert run_process([str(app)], cwd=root, timeout=10).returncode == 0

    main.write_text('extern "C" const u08[3] unknown; '
                    'fn main(i32 argc, char** argv) -> i32 { return (i32)unknown[0]; }')
    invoke("check", 1, b"foreign or imported global needs a verified storage")
    main.write_text('include "payload.blob"; import "payload.blob"; '
                    'fn main(i32 argc, char** argv) -> i32 { return (i32)bytes[3]; }')
    invoke("check", 1, b"CAT1010")

    main.write_text(good)
    for invalid in (
        fixture.replace("0x40100040", "0xc0100040").replace("elf_section(file, 1, 1, 2, data", "elf_section(file, 1, 1, 3, data"),
        fixture.replace("u08[3]", "u08[4]"),
        fixture.replace('"%s_data", identity)', '"%s_other", identity)'),
    ):
        make_generator(invalid)
        invoke("build", 1, b"generated immutable byte declaration does not match")

    # Two distinct generator owners must not claim the same native identity.
    fixed = fixture.replace('"%s_data", identity)', '"%s_data", "fixed_payload")')
    fixed = fixed.replace('identity, identity, identity, value ? value : 1',
                          'identity, "fixed_payload", "fixed_payload", value ? value : 1')
    make_generator(fixed)
    (root / "second.blob").write_text("9")
    main.write_text('include "payload.blob"; include "second.blob"; '
                    'fn main(i32 argc, char** argv) -> i32 { return 0; }')
    invoke("build", 1, b"generated immutable native payload symbol conflicts")

    print("PASS exact immutable payload bytes, cached proof, unknown foreign storage, range, writable/mismatched/missing payload and cross-owner collision rejection")
