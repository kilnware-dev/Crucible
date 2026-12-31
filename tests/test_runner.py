from pathlib import Path
import subprocess
import time
import sys
import tempfile
import unittest
from threading import Barrier, Lock
from contextlib import redirect_stdout, redirect_stderr
from io import StringIO
from unittest.mock import patch

import run
from shell_runner import run_shell
from process_runner import run_process, exit_description

CRASH_PROBE = None
CRASH_PROBE_CONFIG = None
if "--crash-probe" in sys.argv:
    index = sys.argv.index("--crash-probe")
    CRASH_PROBE = sys.argv[index + 1]
    del sys.argv[index:index + 2]
if "--crash-probe-config" in sys.argv:
    index = sys.argv.index("--crash-probe-config")
    CRASH_PROBE_CONFIG = sys.argv[index + 1]
    del sys.argv[index:index + 2]


class RunnerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "main.cb").write_text("source", encoding="utf-8")
        self.source = self.root / "main.cb"

    def test_manifest_validation_and_discovery(self):
        (self.root / "suite.toml").write_text('[example]\nsource = "main.cb"\nrun = { exit = 42 }\n', encoding="utf-8")
        self.assertEqual(run.load_suites(self.root)[0][0], "example")
        (self.root / "suite.toml").write_text('[example]\nsource = "../missing.cb"\ncompile = true\n', encoding="utf-8")
        with self.assertRaises(run.TestError):
            run.load_suites(self.root)
        (self.root / "suite.toml").write_text('[example]\nsource = "main.cb"\ncompile = true\nreject = "x"\n', encoding="utf-8")
        with self.assertRaises(run.TestError):
            run.load_suites(self.root)

    def test_source_paths_are_explicit_and_resolved_from_suite(self):
        shared = self.root / "shared"
        shared.mkdir()
        suite = self.root / "suite.toml"
        suite.write_text('[example]\nsource = "main.cb"\nsource-paths = ["shared"]\ncompile = true\n', encoding="utf-8")
        case = run.load_suites(self.root)[0]
        self.assertEqual(case[6], (shared.resolve(),))
        generation = self.root / ".build/debug"
        generation.mkdir(parents=True, exist_ok=True)
        (generation / ("program.exe" if sys.platform == "win32" else "program")).touch()
        result = subprocess.CompletedProcess([], 0, b"Build succeeded", b"")
        with patch.object(run, "execute", return_value=result):
            run.run_case(Path("compiler"), case, self.root, 1)
        manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
        self.assertIn('    source-paths:\n      - "' + shared.resolve().as_posix() + '"', manifest)
        for invalid in ('"shared"', '["missing"]', '["shared", "shared"]', '["/absolute"]'):
            suite.write_text(f'[example]\nsource = "main.cb"\nsource-paths = {invalid}\ncompile = true\n', encoding="utf-8")
            with self.assertRaises(run.TestError):
                run.load_suites(self.root)

    def test_platform_restricted_case_discovery_and_skip(self):
        suite = self.root / "suite.toml"
        suite.write_text('[native]\nsource = "main.cb"\nplatforms = ["win32"]\ncompile = true\n', encoding="utf-8")
        self.assertEqual(run.load_suites(self.root)[0][4], ("win32",))
        output = StringIO()
        with patch.object(run, "ROOT", self.root), patch.object(run.sys, "platform", "linux"), redirect_stdout(output):
            self.assertEqual(run.main(["--compiler", "not-required"]), 0)
        self.assertIn("SKIP native: requires win32", output.getvalue())
        self.assertIn("0 passed, 0 failed, 1 skipped", output.getvalue())
        for invalid in ('[]', '["other"]', '["linux", "linux"]', '"win32"'):
            suite.write_text(f'[native]\nsource = "main.cb"\nplatforms = {invalid}\ncompile = true\n', encoding="utf-8")
            with self.assertRaises(run.TestError):
                run.load_suites(self.root)

    def test_conformance_filter_and_draft_skip(self):
        suite = self.root / "suite.toml"
        suite.write_text('[draft]\nsource = "main.cb"\nbasis = "draft"\ncompile = true\n'
                         '[implementation]\nsource = "main.cb"\nbasis = "implementation"\ncompile = true\n'
                         '[normative]\nsource = "main.cb"\ncompile = true\n', encoding="utf-8")
        output = StringIO()
        with patch.object(run, "ROOT", self.root), redirect_stdout(output):
            self.assertEqual(run.main(["--list", "--conformance-only"]), 0)
        self.assertEqual(output.getvalue(), "normative\n")
        output = StringIO()
        with patch.object(run, "ROOT", self.root), redirect_stdout(output):
            self.assertEqual(run.main(["--compiler", "not-required", "--test", "draft"]), 0)
        self.assertIn("unresolved draft expectation", output.getvalue())

    def test_compile_requires_output(self):
        case = ("test", self.source, "compile", True)
        result = subprocess.CompletedProcess([], 0, b"Build succeeded", b"")
        with patch.object(run, "execute", return_value=result):
            with self.assertRaises(run.TestError):
                run.run_case(Path("compiler"), case, self.root, 1)
            generation = self.root / ".build/debug"
            generation.mkdir(parents=True, exist_ok=True)
            (generation / ("program.exe" if sys.platform == "win32" else "program")).touch()
            run.run_case(Path("compiler"), case, self.root, 1)

    def test_rejection_requires_expected_diagnostic(self):
        case = ("test", self.source, "reject", "CAT1006")
        good = subprocess.CompletedProcess([], 0, b"Check failed\nmain.cb(1,1): error CAT1006: concept constraints not satisfied", b"")
        for item in (subprocess.CompletedProcess([], 2, good.stdout, b""),
                     subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1001: syntax", b""),
                     subprocess.CompletedProcess([], 0, b"Check failed", b"")):
            with self.subTest(item=item), patch.object(run, "execute", return_value=item), self.assertRaises(run.TestError):
                run.run_case(Path("compiler"), case, self.root, 1)
        with patch.object(run, "execute", return_value=good):
            run.run_case(Path("compiler"), case, self.root, 1)
            run.run_case(Path("compiler"), ("test", self.source, "reject",
                {"code": "CAT1006", "message": "concept constraints not satisfied"}), self.root, 1)
            with self.assertRaises(run.TestError):
                run.run_case(Path("compiler"), ("test", self.source, "reject",
                    {"code": "CAT1006", "message": "unrelated error"}), self.root, 1)

    def test_rejection_message_must_match_the_expected_code(self):
        result = subprocess.CompletedProcess([], 0,
            b"Check failed\nerror CAT1006: unrelated\nerror CAT1001: expected text", b"")
        with patch.object(run, "execute", return_value=result), self.assertRaises(run.TestError):
            run.run_case(Path("compiler"), ("test", self.source, "reject",
                {"code": "CAT1006", "message": "expected text"}), self.root, 1)

    def test_stdlib_rejection_preserves_test_kind(self):
        self.source.write_text('include <std>;\n', encoding='utf-8')
        case = ("test", self.source, "reject", "CAT1009")
        result = subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1009: constraints", b"")
        with patch.object(run, "execute", return_value=result) as execute:
            run.run_case(Path("compiler"), case, self.root, 1)
            self.assertEqual(execute.call_args.args[3], b"check program\nexit\n")

    def test_project_library_contracts(self):
        for source, expected in (("include <clib>;", {"clib"}),
                                 ("include <windows>;", {"windows"}),
                                 ("include <linux>;", {"linux"}),
                                 ("include <std>;", {"std", "clib"} | ({"windows"} if run.os.name == "nt" else {"linux"})),
                                 ("include <amalgam>;", {"amalgam", "std", "clib"} | ({"windows"} if run.os.name == "nt" else {"linux"}))):
            with self.subTest(source=source):
                self.source.write_text(source, encoding="utf-8")
                result = subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1009: constraints", b"")
                with patch.object(run, "execute", return_value=result):
                    run.run_case(Path("compiler"), ("test", self.source, "reject", "CAT1009"), self.root, 1)
                manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
                targets = manifest.split("\ntargets:\n", 1)[1]
                for name in ("clib", "std", "windows", "linux", "amalgam"):
                    self.assertEqual(f"  {name}:\n" in targets, name in expected)
                self.assertNotIn("  std_win32:\n", targets)
                if "clib" in expected:
                    self.assertIn("  clib:\n    type: interface\n", manifest)

    def shared_library_fixture(self, batch=False):
        compiler = self.root / "compiler"
        compiler.write_bytes(b"compiler fixture")
        repo = self.root / "repository"
        for name in ("clib", "std", "windows", "linux"):
            library = repo / "libs" / name
            library.mkdir(parents=True)
            (library / "main.cb").write_text(f"source for {name}", encoding="utf-8")
        return compiler, repo, run.SharedLibraries(compiler, self.root / "shared", 1, repo, batch=batch)

    def test_shared_library_cache_builds_once_without_sharing_case_files(self):
        compiler, repo, cache = self.shared_library_fixture()
        builds = []
        lock = Lock()
        def execute(command, cwd, timeout, commands):
            with lock:
                builds.append(commands)
            # Delay enough to have another worker waiting for this closure.
            time.sleep(.025)
            output = cwd / ".build/debug"
            output.mkdir(parents=True)
            names = [line.split()[1] for line in commands.decode().splitlines() if line.startswith("build ")]
            extension = ".lib" if run.os.name == "nt" else ".a"
            for name in names:
                (output / (name + ".cbi")).write_bytes(name.encode())
                if name != "clib":
                    (output / (name + extension)).write_bytes(name.encode())
            result = subprocess.CompletedProcess(command, 0, b"Build succeeded\n", b"")
            result.command_results = [b"Build succeeded\n"] * len(names)
            return result
        cases = [self.root / f"case{i}" for i in range(8)]
        for work in cases:
            work.mkdir()
        libraries = {"clib", "std"}
        from concurrent.futures import ThreadPoolExecutor
        with patch.object(run, "execute", side_effect=execute):
            with ThreadPoolExecutor(max_workers=8) as pool:
                copies = list(pool.map(lambda work: cache.materialize(libraries, work), cases))
            self.assertEqual(len(builds), 1)
            self.assertEqual(len(set(copies)), 8)
            (copies[0] / "std.cbi").write_bytes(b"case-private change")
            self.assertEqual((copies[1] / "std.cbi").read_bytes(), b"std")
            # A different exact library set cannot see unrelated descriptors.
            other = self.root / "other"
            other.mkdir()
            library_copy = cache.materialize({"windows"}, other)
            self.assertEqual(len(builds), 2)
            self.assertFalse((library_copy / "std.cbi").exists())
            self.assertTrue((library_copy / "windows.cbi").is_file())
            (repo / "libs/std/main.cb").write_text("changed source", encoding="utf-8")
            changed = self.root / "changed"
            changed.mkdir()
            with self.assertRaisesRegex(run.TestError, "changed during this test invocation"):
                cache.materialize(libraries, changed)

    def test_shared_batch_library_cache_builds_ordered_closure_once(self):
        compiler, repo, cache = self.shared_library_fixture(batch=True)
        builds = []
        def execute(command, cwd, timeout):
            self.assertEqual(command[1:3], ["--batch", "build"])
            name = command[-1]
            builds.append(name)
            output = cwd / ".build/debug"
            output.mkdir(parents=True, exist_ok=True)
            (output / (name + ".cbi")).write_bytes(name.encode())
            if name != "clib":
                extension = ".lib" if run.os.name == "nt" else ".a"
                (output / (name + extension)).write_bytes(name.encode())
            return subprocess.CompletedProcess(command, 0, b"Build succeeded\n", b"")
        libraries = {"clib", "std"}
        cases = [self.root / f"case{i}" for i in range(8)]
        for work in cases:
            work.mkdir()
        from concurrent.futures import ThreadPoolExecutor
        with patch.object(run, "execute", side_effect=execute):
            with ThreadPoolExecutor(max_workers=8) as pool:
                copies = list(pool.map(lambda work: cache.materialize(libraries, work), cases))
            self.assertEqual(builds, ["clib", "std"])
            (copies[0] / "std.cbi").write_bytes(b"private mutation")
            self.assertEqual((copies[1] / "std.cbi").read_bytes(), b"std")
            manifest = cache.root / "clib+std" / "cinnabar.yaml"
            original = manifest.read_bytes()
            manifest.write_text("changed settings", encoding="utf-8")
            with self.assertRaisesRegex(run.TestError, "changed during this test invocation"):
                cache.prepare(libraries)
            manifest.write_bytes(original)
            with self.assertRaisesRegex(run.TestError, "changed during this test invocation"):
                cache.prepare(libraries)
            self.assertEqual(builds, ["clib", "std"])

    def test_shared_batch_completed_artifact_loss_poisons_cache(self):
        compiler, repo, cache = self.shared_library_fixture(batch=True)
        def execute(command, cwd, timeout):
            name = command[-1]
            output = cwd / ".build/debug"
            output.mkdir(parents=True, exist_ok=True)
            (output / (name + ".cbi")).write_bytes(name.encode())
            if name != "clib":
                extension = ".lib" if run.os.name == "nt" else ".a"
                (output / (name + extension)).write_bytes(name.encode())
            return subprocess.CompletedProcess(command, 0, b"Build succeeded\n", b"")
        with patch.object(run, "execute", side_effect=execute) as build:
            output = cache.prepare({"clib", "std"})
            artifact = output / "std.cbi"
            original = artifact.read_bytes()
            artifact.unlink()
            with self.assertRaisesRegex(run.TestError, "no complete artifact"):
                cache.prepare({"clib", "std"})
            artifact.write_bytes(original)
            with self.assertRaisesRegex(run.TestError, "no complete artifact"):
                cache.prepare({"clib", "std"})
            self.assertEqual(build.call_count, 2)

    def test_shared_batch_failure_is_not_an_expected_program_rejection(self):
        compiler, repo, cache = self.shared_library_fixture(batch=True)
        self.source.write_text("include <std>;", encoding="utf-8")
        work = self.root / "case"
        work.mkdir()
        failed = subprocess.CompletedProcess([], 2, b"Build failed\nerror CAT1006: library failure", b"dependency build failed")
        with patch.object(run, "execute", return_value=failed) as execute:
            for index in range(2):
                with self.assertRaisesRegex(run.TestError, "shared library preparation failed"):
                    run.run_case(compiler, ("test", self.source, "reject", "CAT1006"),
                                 work, 1, cache, batch=True)
            self.assertEqual(execute.call_count, 1)

    def test_shared_batch_missing_artifact_is_cached_failure(self):
        compiler, repo, cache = self.shared_library_fixture(batch=True)
        result = subprocess.CompletedProcess([], 0, b"Build succeeded\n", b"")
        with patch.object(run, "execute", return_value=result) as execute:
            for index in range(2):
                with self.assertRaisesRegex(run.TestError, "no complete artifact"):
                    cache.prepare({"clib", "std"})
            self.assertEqual(execute.call_count, 2)

    def test_shared_batch_compiler_mutation_is_rejected(self):
        compiler, repo, cache = self.shared_library_fixture(batch=True)
        compiler.write_bytes(b"changed")
        with patch.object(run, "execute") as execute:
            with self.assertRaisesRegex(run.TestError, "compiler changed"):
                cache.prepare({"clib", "std"})
            execute.assert_not_called()

    def test_shared_library_failure_is_not_an_expected_program_rejection(self):
        compiler, repo, cache = self.shared_library_fixture()
        self.source.write_text("include <std>;", encoding="utf-8")
        work = self.root / "case"
        work.mkdir()
        failed = subprocess.CompletedProcess([], 0, b"[std] Build failed\nerror CAT1006: library failure", b"")
        failed.command_results = [b"Build succeeded\n", b"Build failed\nerror CAT1006: library failure"]
        with patch.object(run, "execute", return_value=failed) as execute:
            for index in range(2):
                with self.assertRaisesRegex(run.TestError, "shared library preparation failed"):
                    run.run_case(compiler, ("test", self.source, "reject", "CAT1006"), work, 1, cache)
            self.assertEqual(execute.call_count, 1, "failed preparation must not retry or compile a case")

    def test_cached_manifest_preserves_contract_and_fixture_isolation(self):
        from unittest.mock import Mock
        compiler = self.root / "compiler"
        self.source.write_text("include <std>;", encoding="utf-8")
        case = ("test", self.source, "reject", "CAT1009")
        result = subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1009: constraints", b"")
        cache = Mock()
        private = self.root / ".test-libraries"
        cache.materialize.return_value = private
        with patch.object(run, "execute", return_value=result):
            run.run_case(compiler, case, self.root, 1, cache)
        manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
        self.assertIn("    library-paths:", manifest)
        self.assertIn("  clib:\n    type: interface", manifest)
        self.assertNotIn("  std:\n    type:", manifest)
        cache.materialize.assert_called_once()
        (self.root / "libraries.json").write_text('{"custom":{"entry":"main.cb","type":"static"}}', encoding="utf-8")
        with patch.object(run, "execute", return_value=result):
            run.run_case(compiler, case, self.root, 1, cache)
        manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
        self.assertNotIn("    library-paths:", manifest)
        self.assertIn("  std:\n    type: static", manifest)
        self.assertIn("  custom:\n    type: static", manifest)
        cache.materialize.assert_called_once()

    def test_library_cache_is_opt_in_and_default_workers_are_eight(self):
        compiler = self.root / "compiler"
        compiler.write_bytes(b"compiler fixture")
        (self.root / "suite.toml").write_text('[example]\nsource = "main.cb"\ncompile = true\n', encoding="utf-8")
        with patch.object(run, "ROOT", self.root), patch.object(run, "run_cases", return_value=0) as cases, redirect_stdout(StringIO()):
            self.assertEqual(run.main(["--compiler", str(compiler)]), 0)
            self.assertEqual(cases.call_args.args[4], 8)
            self.assertIsNone(cases.call_args.kwargs["shared_libraries"])
            self.assertEqual(run.main(["--compiler", str(compiler), "--library-cache"]), 0)
            self.assertIsInstance(cases.call_args.kwargs["shared_libraries"], run.SharedLibraries)

    def test_state_proof_audit_is_opt_in(self):
        compiler = self.root / "compiler"
        compiler.write_bytes(b"compiler fixture")
        (self.root / "suite.toml").write_text('[example]\nsource = "main.cb"\ncompile = true\n', encoding="utf-8")
        with patch.object(run, "ROOT", self.root), patch.object(run, "run_cases", return_value=0) as cases, redirect_stdout(StringIO()):
            self.assertEqual(run.main(["--compiler", str(compiler), "--state-proofs"]), 0)
            self.assertTrue(cases.call_args.kwargs["state_proofs"])
        self.assertIn("profiles:\n  debug:\n    optimization: O0\n    proofs: false", run.manifest_header(compiler, "program"))
        self.assertIn("profiles:\n  debug:\n    optimization: O0\n    proofs: true", run.manifest_header(compiler, "program", True))

    def test_manifest_semantic_platform_types(self):
        result = subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1009: constraints", b"")
        with patch.object(run, "execute", return_value=result):
            run.run_case(Path("compiler"), ("test", self.source, "reject", "CAT1009"), self.root, 1)
        manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
        self.assertIn("compiler: ", manifest)
        platforms = manifest.split("\nplatforms:\n", 1)[1].split("\ntargets:\n", 1)[0]
        self.assertIn("  host:\n    triple: host\n    inherit-target-types: true", platforms)
        self.assertIn("  windows:\n    triple: x86_64-pc-windows-msvc\n    types:\n      - std::platform::Windows", platforms)
        self.assertIn("  linux:\n    triple: x86_64-unknown-linux-gnu\n    types:\n      - std::platform::Linux", platforms)

    def test_dependency_failure_cannot_satisfy_rejection(self):
        result = subprocess.CompletedProcess([], 0, b"Build failed\nerror CAT1009: dependency\n[startup] Opening default target program\nBuild failed", b"")
        with patch.object(run, "execute", return_value=result), self.assertRaisesRegex(run.TestError, "library startup failed"):
            run.run_case(Path("compiler"), ("test", self.source, "reject", "CAT1009"), self.root, 1)

    def test_async_dependency_failure_cannot_satisfy_rejection(self):
        result = subprocess.CompletedProcess([], 0,
            b"[startup] Opening selected target program\n[std] Build failed\n"
            b"error CAT1009: dependency\n[program] Build failed\n", b"")
        with patch.object(run, "execute", return_value=result), self.assertRaisesRegex(run.TestError, "library startup failed"):
            run.run_case(Path("compiler"), ("test", self.source, "reject", "CAT1009"), self.root, 1)

    def test_batch_negative_uses_selected_status_and_no_artifact(self):
        compiler = Path("compiler")
        case = ("test", self.source, "reject", {"code": "CAT1006", "message": "expected text"})
        diagnostic = b"Check failed\nerror CAT1006: expected text\n"
        for code in (0, 2, 3, -11):
            with self.subTest(code=code), patch.object(run, "execute",
                    return_value=subprocess.CompletedProcess([], code, diagnostic, b"")) as execute:
                with self.assertRaisesRegex(run.TestError, "unexpected batch compilation result"):
                    run.run_case(compiler, case, self.root, 1, batch=True)
                self.assertEqual(execute.call_count, 1)  # No retry via shell.
        dependency = subprocess.CompletedProcess([], 1, diagnostic, b"dependency check failed: dependency\n")
        with patch.object(run, "execute", return_value=dependency), self.assertRaisesRegex(run.TestError, "unexpected batch compilation result"):
            run.run_case(compiler, case, self.root, 1, batch=True)
        with patch.object(run, "execute", return_value=subprocess.CompletedProcess([], 0, diagnostic, dependency.stderr)), self.assertRaisesRegex(run.TestError, "library startup failed"):
            run.run_case(compiler, case, self.root, 1)
        for stdout in (b"error CAT1006: expected text\n",
                       b"Check failed\nerror CAT1001: expected text\n",
                       b"Check failed\nerror CAT1006: unrelated\n"):
            with self.subTest(stdout=stdout), patch.object(run, "execute",
                    return_value=subprocess.CompletedProcess([], 1, stdout, b"")):
                with self.assertRaises(run.TestError):
                    run.run_case(compiler, case, self.root, 1, batch=True)
        with patch.object(run, "execute",
                return_value=subprocess.CompletedProcess([], 1, diagnostic, b"")) as execute:
            run.run_case(compiler, case, self.root, 1, batch=True)
            self.assertEqual(execute.call_args.args,
                (["compiler", "--batch", "check", str(self.root / "cinnabar.yaml"), "program"], self.root, 1))
            output = self.root / ".build/debug"
            output.mkdir(parents=True)
            (output / ("program.exe" if run.os.name == "nt" else "program")).touch()
            with self.assertRaisesRegex(run.TestError, "unexpectedly produced an executable"):
                run.run_case(compiler, case, self.root, 1, batch=True)

    def test_batch_compile_and_run_preserve_artifact_and_runtime_checks(self):
        compiler = Path("compiler")
        case = ("test", self.source, "run", {"exit": 42, "stdout": "hello\n", "stderr": "warning\n"})
        calls = []
        def execute(command, cwd, timeout, commands=None):
            calls.append(command)
            self.assertIsNone(commands)
            if "--batch" in command:
                self.assertEqual(command[1:3], ["--batch", "build"])
                generation = cwd / ".build/debug"
                generation.mkdir(parents=True, exist_ok=True)
                (generation / ("program.exe" if run.os.name == "nt" else "program")).touch()
                return subprocess.CompletedProcess(command, 0, b"Build succeeded\n", b"")
            return subprocess.CompletedProcess(command, 42, b"hello\n", b"warning\n")
        with patch.object(run, "execute", side_effect=execute):
            run.run_case(compiler, case, self.root, 1, batch=True)
            self.assertEqual(len(calls), 2)
            wrong = ("test", self.source, "run", {"exit": 42, "stderr": "wrong"})
            with self.assertRaisesRegex(run.TestError, "unexpected stderr"):
                run.run_case(compiler, wrong, self.root, 1, batch=True)
        (self.root / ".build/debug" / ("program.exe" if run.os.name == "nt" else "program")).unlink()
        with patch.object(run, "execute", return_value=subprocess.CompletedProcess([], 0, b"Build succeeded\n", b"")):
            with self.assertRaisesRegex(run.TestError, "produced no executable"):
                run.run_case(compiler, ("test", self.source, "compile", True), self.root, 1, batch=True)

    def test_batch_keeps_custom_library_fixture_in_shell_and_cache_isolation(self):
        from unittest.mock import Mock
        compiler = Path("compiler")
        cache = Mock()
        self.source.write_text("include <std>;", encoding="utf-8")
        (self.root / "libraries.json").write_text('{"custom":{"entry":"main.cb","type":"static"}}', encoding="utf-8")
        result = subprocess.CompletedProcess([], 0, b"Check failed\nerror CAT1006: expected\n", b"")
        with patch.object(run, "execute", return_value=result) as execute:
            run.run_case(compiler, ("test", self.source, "reject", "CAT1006"), self.root, 1, cache, batch=True)
            self.assertEqual(execute.call_args.args[3], b"check program\nexit\n")
        cache.materialize.assert_not_called()
        cache.prepare.assert_not_called()
        manifest = (self.root / "cinnabar.yaml").read_text(encoding="utf-8")
        self.assertIn("  custom:\n    type: static", manifest)
        self.assertNotIn("    library-paths:", manifest)

    def test_batch_opt_in_does_not_change_cache_policy(self):
        compiler = self.root / "compiler"
        compiler.write_bytes(b"compiler fixture")
        (self.root / "suite.toml").write_text('[example]\nsource = "main.cb"\ncompile = true\n', encoding="utf-8")
        with patch.object(run, "ROOT", self.root), patch.object(run, "run_cases", return_value=0) as cases, redirect_stdout(StringIO()):
            self.assertEqual(run.main(["--compiler", str(compiler)]), 0)
            self.assertFalse(cases.call_args.kwargs["batch"])
            self.assertEqual(run.main(["--compiler", str(compiler), "--batch"]), 0)
            self.assertTrue(cases.call_args.kwargs["batch"])
            self.assertIsNone(cases.call_args.kwargs["shared_libraries"])
            self.assertEqual(run.main(["--compiler", str(compiler), "--batch", "--library-cache"]), 0)
            self.assertTrue(cases.call_args.kwargs["batch"])
            self.assertIsInstance(cases.call_args.kwargs["shared_libraries"], run.SharedLibraries)

    def test_run_checks_exit_and_output(self):
        case = ("test", self.source, "run", {"exit": 42, "stdout": "hello\n"})
        def execute(command, cwd, timeout, commands=None):
            if len(command) > 1:
                generation = cwd / ".build/debug"
                generation.mkdir(parents=True, exist_ok=True)
                (generation / ("program.exe" if sys.platform == "win32" else "program")).touch()
                return subprocess.CompletedProcess(command, 0, b"Build succeeded", b"")
            return subprocess.CompletedProcess(command, 42, b"hello\n", b"")
        with patch.object(run, "execute", side_effect=execute):
            run.run_case(Path("compiler"), case, self.root, 1)
        case = ("test", self.source, "run", {"exit": 42, "stdout": "wrong"})
        with patch.object(run, "execute", side_effect=execute), self.assertRaises(run.TestError):
            run.run_case(Path("compiler"), case, self.root, 1)

    def test_parallel_workers_isolate_work_and_report_failures(self):
        barrier = Barrier(2, timeout=5)
        lock = Lock()
        seen = set()
        cases = [(name, self.source, "compile", True) for name in ("a", "b")]
        def fake(compiler, case, work, timeout):
            self.assertTrue(work.is_dir())
            with lock:
                self.assertNotIn(work, seen)
                seen.add(work)
            barrier.wait()
            if case[0] == "b":
                raise run.TestError("expected failure")
        stdout, stderr = StringIO(), StringIO()
        with patch.object(run, "run_case", side_effect=fake), redirect_stdout(stdout), redirect_stderr(stderr):
            self.assertEqual(run.run_cases(Path("compiler"), cases, self.root, 1, 2), 1)
        self.assertEqual(len(seen), 2)
        self.assertNotIn("START", stdout.getvalue())
        self.assertIn("PASS a", stdout.getvalue())
        self.assertIn("FAIL b: expected failure", stderr.getvalue())

    def test_serial_worker_mode(self):
        cases = [(name, self.source, "compile", True) for name in ("a", "b")]
        with patch.object(run, "run_case") as fake, redirect_stdout(StringIO()):
            self.assertEqual(run.run_cases(Path("compiler"), cases, self.root, 1, 1), 0)
        self.assertEqual([call.args[1][0] for call in fake.call_args_list], ["a", "b"])

    def test_numbered_stages_finish_before_next_stage(self):
        barrier = Barrier(2, timeout=5)
        lock = Lock()
        completed = []
        cases = [(name, self.source, "compile", True) for name in
                 ("01_next/topic/c", "00_foundation/topic/a", "00_foundation/topic/b")]
        def fake(compiler, case, work, timeout):
            if case[0].startswith("00_"):
                barrier.wait()
                with lock:
                    completed.append(case[0])
            else:
                with lock:
                    self.assertEqual(len(completed), 2)
                    completed.append(case[0])
        with patch.object(run, "run_case", side_effect=fake), redirect_stdout(StringIO()):
            self.assertEqual(run.run_cases(Path("compiler"), cases, self.root, 1, 2), 0)
        self.assertEqual(completed[-1], "01_next/topic/c")

    def test_asynchronous_shell_waits_for_terminal_status(self):
        # A subprocess test double for the console protocol, not a compiler.
        script = self.root / "console.py"
        script.write_text(r'''import sys
import time
from pathlib import Path
print("crucible> ", end="", flush=True)
polls = 0
for line in sys.stdin:
    command = line.strip()
    if command == "exit":
        assert polls >= 2, "exited before the build completed"
        break
    if command.startswith("await-build"):
        print("pending")
    elif command.startswith("status"):
        polls += 1
        if polls == 1:
            print("pending")
        else:
            Path("artifact").touch()
            print("Build succeeded")
    elif command == "sync":
        print("[crucible] synchronized")
    print("crucible> ", end="", flush=True)
''', encoding="utf-8")
        result = run_shell([sys.executable, "-u", str(script)], cwd=self.root,
                           input=b"build program\nexit\n", timeout=3)
        self.assertEqual(result.returncode, 0)
        self.assertTrue((self.root / "artifact").is_file())
        self.assertIn(b"Build succeeded", result.command_results[-1])

    def test_asynchronous_shell_reports_failed_check_and_timeout(self):
        script = self.root / "console.py"
        script.write_text(r'''import sys
print("crucible> ", end="", flush=True)
for line in sys.stdin:
    command = line.strip()
    if command == "exit":
        break
    if command.startswith("check"):
        print("pending" if sys.argv[1] == "timeout" else "Check failed")
        if sys.argv[1] != "timeout":
            print("error CAT1006: invalid member")
    elif command == "sync":
        print("[crucible] synchronized")
    print("crucible> ", end="", flush=True)
''', encoding="utf-8")
        args = [sys.executable, "-u", str(script)]
        result = run_shell(args + ["reject"], cwd=self.root,
                           input=b"check program\nexit\n", timeout=3, allow_failure=True)
        self.assertIn(b"error CAT1006", result.command_results[-1])
        with self.assertRaisesRegex(RuntimeError, "check program failed"):
            run_shell(args + ["reject"], cwd=self.root,
                      input=b"check program\nexit\n", timeout=3)
        with self.assertRaisesRegex(RuntimeError, "timed out|did not complete"):
            run_shell(args + ["timeout"], cwd=self.root,
                      input=b"check program\nexit\n", timeout=.2)

    def test_crashing_shell_reports_case_and_diagnostics(self):
        script = self.root / "console.py"
        script.write_text(
            'import os, sys\n'
            'print("crucible> ", end="", flush=True)\n'
            'sys.stdin.readline()\n'
            'print("before crash", flush=True)\n'
            'print("assertion detail", file=sys.stderr, flush=True)\n'
            'os._exit(7)\n', encoding="utf-8")
        with self.assertRaises(RuntimeError) as raised:
            run_shell([sys.executable, "-u", str(script)], cwd=self.root,
                      input=b"build program\nexit\n", timeout=3)
        message = str(raised.exception)
        self.assertIn("shell exit: 7", message)
        self.assertIn("before crash", message)
        self.assertIn("assertion detail", message)

    def test_abnormal_exit_and_timeout_capture_both_streams(self):
        exit_command = "import os; print('before failure', flush=True); print('detail', file=__import__('sys').stderr, flush=True); os._exit(7)"
        result = run_process([sys.executable, "-c", exit_command], cwd=self.root, timeout=3)
        self.assertEqual(result.returncode, 7)
        self.assertIn(b"before failure", result.stdout)
        self.assertIn(b"detail", result.stderr)
        if sys.platform != "win32":
            import signal
            crash = run_process([sys.executable, "-c",
                                 "import os,resource; resource.setrlimit(resource.RLIMIT_CORE,(0,0)); print('before abort',flush=True); os.abort()"],
                                cwd=self.root, timeout=3)
            self.assertEqual(crash.returncode, -signal.SIGABRT)
            self.assertIn("SIGABRT", exit_description(crash.returncode))
            self.assertIn(b"before abort", crash.stdout)
        with self.assertRaises(run.TestError) as raised:
            run.execute([sys.executable, "-u", "-c",
                         "import sys,time; print('timeout output'); print('timeout detail', file=sys.stderr); time.sleep(10)"],
                        self.root, 1)
        self.assertIn("timeout output", str(raised.exception))
        self.assertIn("timeout detail", str(raised.exception))

    def test_process_tree_cleaned_when_parent_exits(self):
        script = self.root / "parent.py"
        child = ("from pathlib import Path; import time; "
                 "Path('ready').touch(); time.sleep(2); Path('orphan').touch()")
        script.write_text(
            "import subprocess, sys, time\nfrom pathlib import Path\n"
            f"subprocess.Popen([sys.executable, '-c', {child!r}], "
            "stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
            "while not Path('ready').exists(): time.sleep(.02)\n"
            "sys.exit(7)\n", encoding="utf-8")
        result = run_process([sys.executable, str(script)], cwd=self.root, timeout=4)
        self.assertEqual(result.returncode, 7)
        self.assertTrue((self.root / "ready").exists())
        time.sleep(2.2)
        self.assertFalse((self.root / "orphan").exists(), "child survived cleanup")

        (self.root / "ready").unlink()
        script.write_text(script.read_text().replace("time.sleep(2);", "time.sleep(4);")
                          .replace("sys.exit(7)", "time.sleep(30)"), encoding="utf-8")
        with self.assertRaisesRegex(RuntimeError, "timed out"):
            run_process([sys.executable, str(script)], cwd=self.root, timeout=2)
        self.assertTrue((self.root / "ready").exists())
        time.sleep(2.3)
        self.assertFalse((self.root / "orphan").exists(), "child survived timeout cleanup")

    if CRASH_PROBE is not None:
        def test_msvc_crt_assert_and_abort_without_dialogs(self):
            probes = [("--crucible-assert-probe", b"crucible assertion probe"),
                      ("--crucible-abort-probe", b"crucible abort probe")]
            if CRASH_PROBE_CONFIG == "Debug":
                probes.append(("--crucible-debug-assert-probe", b"crucible debug assertion probe"))
            for flag, diagnostic in probes:
                with self.subTest(flag=flag):
                    result = run_process([CRASH_PROBE, flag], cwd=self.root, timeout=5)
                    self.assertNotEqual(result.returncode, 0, "assert/abort must not return success")
                    self.assertIn(diagnostic, result.stderr, (exit_description(result.returncode), result.stdout, result.stderr))

    def test_real_process_timeout_and_missing_executable(self):
        with self.assertRaises(run.TestError):
            run.execute([sys.executable, "-c", "import time; time.sleep(2)"], self.root, 0.1)
        with self.assertRaises(run.TestError):
            run.execute([str(self.root / "missing")], self.root, 1)


if __name__ == "__main__":
    unittest.main()
