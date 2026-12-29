"""One-shot generated-object ABI/linkage regression. No .c frontend is configured."""
import json
import os
import pathlib
import shutil
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[4] / "tests"))
from process_runner import run_process

compiler = pathlib.Path(sys.argv[1]).resolve()
fixture = pathlib.Path(__file__).with_name("generator_object.c")

def command(root, operation, status):
    result = run_process([str(compiler), "--batch", operation, str(root / "cinnabar.yaml"), "app"],
                         cwd=root, capture_output=True, timeout=60)
    assert result.returncode == status, (result.args, result.returncode, result.stdout, result.stderr)
    return result

with tempfile.TemporaryDirectory(prefix="crucible-generated-object-") as temporary:
    root = pathlib.Path(temporary)
    generator = root / ("generator.exe" if os.name == "nt" else "generator")
    if os.name == "nt":
        build = ["cl", "/nologo", "/TC", str(fixture), "/Fo" + str(root / "generator.obj"), "/Fe" + str(generator)]
    else:
        build = ["cc", str(fixture), "-o", str(generator)]
    compiled = run_process(build, cwd=root, capture_output=True, timeout=30)
    assert compiled.returncode == 0 and generator.is_file(), (compiled.stdout, compiled.stderr)
    (root / "cinnabar.yaml").write_text(
        'version: "2026.12"\ndefault_target: app\ninterface-generators:\n  .blob: ' +
        json.dumps(generator.as_posix(), ensure_ascii=False) + '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n', encoding="utf-8")
    main = root / "main.cb"
    main.write_text('include "payload.blob"; import "payload.blob"; '
                    'fn main(i32 argc, char** argv) -> i32 { '
                    'if (bytes[1] != 0 || bytes[2] != 255 || layout_value() != 19) return 99; '
                    'return (i32)bytes[0]; }', encoding="utf-8")
    payload = root / "payload.blob"
    payload.write_text("7")
    executable = root / ".build/debug" / ("app.exe" if os.name == "nt" else "app")
    command(root, "check", 0)
    assert not executable.exists()
    command(root, "build", 0)
    standalone = root / "standalone"
    standalone.mkdir()
    copied = standalone / executable.name
    shutil.copyfile(executable, copied)
    copied.chmod(executable.stat().st_mode)
    assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 7
    payload.write_text("9")
    command(root, "build", 0)
    shutil.copyfile(executable, copied)
    assert run_process([str(copied)], cwd=standalone, timeout=10).returncode == 9
    for value, expected in [(253, b"invalid generated native object"), (254, b"generated native object does not match target")]:
        payload.write_text(str(value))
        result = command(root, "check", 1)
        assert expected in result.stdout + result.stderr, (result.stdout, result.stderr)
    # The source contains no frontend, and declarations include an ordinary
    # Cinnabar function definition compiled beside the producer's object.
    print("PASS native generated object, linked declaration function, standalone binary, rebuild, malformed and wrong-target rejection")
