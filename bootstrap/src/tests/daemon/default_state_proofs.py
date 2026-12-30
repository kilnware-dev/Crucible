"""Normal build/check paths verify memory state; only explicit false opts out."""
import pathlib
import subprocess
import sys
import tempfile

compiler = pathlib.Path(sys.argv[1]).resolve()

sources = {
    "null": "fn main(i32 argc, char** argv) -> i32 { i32* p = nullptr; return *p; }",
    "dangling": "fn main(i32 argc, char** argv) -> i32 { i32* p = nullptr; { i32 x = 7; p = &x; } return *p; }",
    "safe": "fn main(i32 argc, char** argv) -> i32 { i32 x = 7; i32* p = &x; return *p - 7; }",
}


def run(root, *args, input=None):
    return subprocess.run([str(compiler), *args], cwd=root, input=input,
                          capture_output=True, text=True, timeout=90)


def project(root, source, profile=None, flag=None, optimization="O0"):
    root.mkdir(exist_ok=True)
    (root / "main.cb").write_text(source)
    config = 'version: "2026.12"\n'
    if profile:
        config += f"defaults:\n  profile: {profile}\nprofiles:\n  {profile}:\n    optimization: {optimization}\n"
        if flag is not None:
            config += f"    proofs: {str(flag).lower()}\n"
    config += "targets:\n  app:\n    type: executable\n    entry: main.cb\n"
    (root / "cinnabar.yaml").write_text(config)


with tempfile.TemporaryDirectory(prefix="crucible-default-state-proofs-") as directory:
    root = pathlib.Path(directory)
    executable = "app.exe" if sys.platform == "win32" else "app"
    for name in ("null", "dangling"):
        for profile in (None, "custom", "release"):
            case = root / (name + "-" + str(profile))
            project(case, sources[name], profile, optimization="O2" if profile == "release" else "O0")
            for operation in ("check", "build"):
                result = run(case, "--batch", operation, "cinnabar.yaml", "app")
                assert result.returncode != 0 and "CAT1010" in result.stdout + result.stderr, result.stdout + result.stderr
                assert not (case / ".build" / (profile or "debug") / executable).exists()
            print("PASS default proof rejects", name, "in", profile or "implicit debug", flush=True)

    for name in ("null", "dangling"):
        case = root / ("legacy-" + name)
        project(case, sources[name], "custom", False)
        result = run(case, "--batch", "check", "cinnabar.yaml", "app")
        assert result.returncode == 0 and "Check succeeded" in result.stdout, result.stdout + result.stderr
        result = run(case, "--batch", "build", "cinnabar.yaml", "app")
        assert result.returncode == 0 and "Build succeeded" in result.stdout, result.stdout + result.stderr
        assert (case / ".build/custom" / executable).exists()
        # Never execute these intentionally invalid legacy artifacts.
        print("PASS explicit proofs:false accepts only legacy", name, flush=True)

    case = root / "safe"
    project(case, sources["safe"])
    result = run(case, "--batch", "check", "cinnabar.yaml", "app")
    assert result.returncode == 0 and "Check succeeded" in result.stdout, result.stdout + result.stderr
    assert not (case / ".build/debug" / executable).exists()
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0 and "Build succeeded" in result.stdout, result.stdout + result.stderr
    result = subprocess.run([str(case / ".build/debug" / executable)], cwd=case, timeout=10)
    assert result.returncode == 0
    print("PASS default proof accepts and builds a real safe pointer access", flush=True)

    case = root / "switch"
    project(case, sources["null"], "custom", False)
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0
    old = (case / ".build/custom" / executable).read_bytes()
    project(case, sources["null"], "custom")  # same profile/output; remove opt-out
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode != 0 and "CAT1010" in result.stdout + result.stderr, result.stdout + result.stderr
    assert (case / ".build/custom" / executable).read_bytes() == old
    # Failed proof must not publish the prior unverified bytes as a new verified generation.
    result = run(case, "--plain", "--no-lsp", "cinnabar.yaml", input="check app\nexit\n")
    assert "CAT1010" in result.stdout + result.stderr and "Check failed" in result.stdout + result.stderr, result.stdout + result.stderr
    print("PASS re-enabling default proofs cannot accept an existing legacy artifact receipt", flush=True)

    # Generated sources have their own native materialization step. The
    # consumer's proof setting must reach it and separate its cache key.
    # Otherwise an unchecked generated archive may be imported by a verified
    # target without ever proving the generated Cinnabar definition.
    import os
    import json
    case = root / "generated"
    case.mkdir()
    generator_source = case / "generator.c"
    standard_fixture = pathlib.Path(__file__).resolve().parents[1] / "manifest/generator_object.c"
    generator_source.write_text(standard_fixture.read_text().replace(
        "return 19;", "i32* p = nullptr; return *p;"))
    generator = case / ("fixture-generator.exe" if os.name == "nt" else "fixture-generator")
    command = (["cl", "/nologo", "/TC", str(generator_source), "/Fo" + str(case / "fixture-generator.obj"),
                "/Fe" + str(generator)] if os.name == "nt" else
               ["cc", str(generator_source), "-o", str(generator)])
    built = subprocess.run(command, cwd=case, capture_output=True, text=True, timeout=60)
    assert built.returncode == 0 and generator.is_file(), built.stdout + built.stderr
    (case / "payload.blob").write_text("7")
    (case / "main.cb").write_text('include "payload.blob"; import "payload.blob"; '
                                  'fn main(i32 argc, char** argv) -> i32 { return 0; }')
    generated_manifest = ('version: "2026.12"\nprofiles:\n  debug:\n    optimization: O0\n'
                          '    proofs: false\ninterface-generators:\n  .blob: ' +
                          json.dumps(generator.as_posix()) +
                          '\ntargets:\n  app:\n    type: executable\n    entry: main.cb\n')
    (case / "cinnabar.yaml").write_text(generated_manifest)
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode == 0 and "Build succeeded" in result.stdout, result.stdout + result.stderr
    cached = list((case / ".build/.crucible-generated").glob("*.snapshot"))
    assert cached, "legacy generator product was not cached"
    (case / "cinnabar.yaml").write_text(generated_manifest.replace("    proofs: false\n", ""))
    result = run(case, "--batch", "build", "cinnabar.yaml", "app")
    assert result.returncode != 0 and "CAT1010" in result.stdout + result.stderr and "null" in result.stdout + result.stderr, result.stdout + result.stderr
    print("PASS default proof rejects a generated unsafe body despite cached legacy product", flush=True)
