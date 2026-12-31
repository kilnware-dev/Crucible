#!/usr/bin/env python3
"""Run Cinnabar executable tests described by suite.toml files."""

import argparse
from concurrent.futures import Future, ThreadPoolExecutor, as_completed
from threading import Lock
import hashlib
import json
import os
import re
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib

from shell_runner import STATUS, run_shell
from process_runner import exit_description, run_process
import proofs
from resident_runner import Residents
from contextlib import nullcontext

ROOT = Path(__file__).resolve().parent


class TestError(Exception):
    pass


def load_suites(root):
    cases = []
    for suite in sorted(root.rglob("suite.toml")):
        try:
            data = tomllib.loads(suite.read_text(encoding="utf-8"))
        except (OSError, UnicodeError, tomllib.TOMLDecodeError) as exc:
            raise TestError(f"{suite}: {exc}") from exc
        prefix = suite.parent.relative_to(root).as_posix()
        for name, case in data.items():
            label = f"{prefix}/{name}" if prefix != "." else name
            if not isinstance(case, dict) or set(case) - {"source", "compile", "check", "run", "reject", "platforms", "basis", "source-paths", "proofs", "state-proofs"}:
                raise TestError(f"{label}: expected a test table with known fields")
            source = case.get("source")
            if not isinstance(source, str) or not source or Path(source).is_absolute():
                raise TestError(f"{label}: source must be a relative path")
            source_path = (suite.parent / source).resolve()
            if not source_path.is_relative_to(suite.parent.resolve()) or not source_path.is_file():
                raise TestError(f"{label}: source must be an existing file inside the suite directory")
            outcomes = set(case) & {"compile", "check", "run", "reject"}
            if len(outcomes) != 1:
                raise TestError(f"{label}: specify exactly one of compile, check, run, or reject")
            kind = next(iter(outcomes))
            expectation = case[kind]
            if kind in ("compile", "check") and expectation is not True:
                raise TestError(f"{label}: {kind} must be true")
            if kind == "reject":
                possibilities = expectation if isinstance(expectation, list) else [expectation]
                if not possibilities:
                    raise TestError(f"{label}: reject alternatives cannot be empty")
                for diagnostic in possibilities:
                    if isinstance(diagnostic, str) and diagnostic:
                        continue
                    if (not isinstance(diagnostic, dict) or set(diagnostic) - {"code", "message", "line", "contains", "excludes"} or
                        not isinstance(diagnostic.get("code"), str) or not diagnostic["code"] or
                        ("message" in diagnostic and (not isinstance(diagnostic["message"], str) or not diagnostic["message"])) or
                        ("line" in diagnostic and (type(diagnostic["line"]) is not int or diagnostic["line"] < 1)) or
                        any(not isinstance(diagnostic.get(key, []), list) or
                            any(not isinstance(item, str) or not item for item in diagnostic.get(key, []))
                            for key in ("contains", "excludes"))):
                        raise TestError(f"{label}: invalid expected rejection diagnostic")
            state_proof = case.get("state-proofs", False)
            if type(state_proof) is not bool or (state_proof and kind not in ("check", "reject")):
                raise TestError(f"{label}: state-proofs must be a boolean on check/reject cases")
            if kind == "run":
                if (not isinstance(expectation, dict) or set(expectation) - {"exit", "stdout", "stderr"}
                    or type(expectation.get("exit")) is not int or not 0 <= expectation["exit"] <= 255
                    or any(not isinstance(expectation[k], str) for k in ("stdout", "stderr") if k in expectation)):
                    raise TestError(f"{label}: run needs exit (0..255) and optional stdout/stderr strings")
            platforms = case.get("platforms", [])
            if (not isinstance(platforms, list) or
                any(p not in ("win32", "linux") for p in platforms) or
                len(platforms) != len(set(platforms)) or
                ("platforms" in case and not platforms)):
                raise TestError(f"{label}: platforms must be a nonempty list of distinct supported hosts")
            basis = case.get("basis", "conformance")
            if basis not in ("conformance", "implementation", "draft"):
                raise TestError(f"{label}: basis must be conformance, implementation, or draft")
            source_paths = case.get("source-paths", [])
            if (not isinstance(source_paths, list) or
                any(not isinstance(path, str) or not path or Path(path).is_absolute() for path in source_paths)):
                raise TestError(f"{label}: source-paths must be a list of relative directories")
            source_paths = [(suite.parent / path).resolve() for path in source_paths]
            if (len(source_paths) != len(set(source_paths)) or
                any(not path.is_dir() or not path.is_relative_to(root.parent.resolve()) for path in source_paths)):
                raise TestError(f"{label}: source-paths must identify distinct existing directories in the repository")
            claim_ids = case.get("proofs", [])
            if (not isinstance(claim_ids, list) or
                any(not isinstance(key, str) or not proofs.CLAIM_ID.fullmatch(key) for key in claim_ids) or
                len(claim_ids) != len(set(claim_ids)) or ("proofs" in case and not claim_ids)):
                raise TestError(f"{label}: proofs must be a nonempty list of distinct claim IDs")
            cases.append((label, source_path, kind, expectation, tuple(platforms), basis, tuple(source_paths), tuple(claim_ids), state_proof))
    return cases


def execute(command, cwd, timeout, commands=None):
    try:
        if commands is not None:
            return run_shell(command, cwd=cwd, input=commands, timeout=timeout, allow_failure=True)
        return run_process(command, cwd=cwd, capture_output=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired, RuntimeError) as exc:
        raise TestError(f"could not complete {command!r}: {exc}") from exc


def details(result):
    stdout = result.stdout
    if hasattr(result, "command_results"):
        stdout = stdout.replace(b"crucible> ", b"")
        stdout = re.sub(rb"(?m)^(?:pending|\[crucible\] synchronized|\[startup\] Opening .*|Manifest: .*|LSP endpoint: .*|Profile: .*|list \| run list .*|open <target> .*|Crucible .*|\[[^\]\r\n]+\] Build succeeded)\r?\n", b"", stdout)
        stdout = re.sub(rb"(?m)^\r?\n(?=\r?\n)", b"", stdout)
    return (f"exit: {exit_description(result.returncode)}\nstdout:\n{stdout.decode('utf-8', errors='replace')}"
            f"\nstderr:\n{result.stderr.decode('utf-8', errors='replace')}")


def normalized_output(value):
    return value.replace(b"\r\n", b"\n")


LIBRARY_TARGETS = (("clib", "interface"), ("windows", "static"), ("linux", "static"), ("std", "static"), ("amalgam", "static"))


def manifest_header(compiler, default_target, state_proofs=False):
    # Match the root manifest's semantic platform environment. Keep host
    # selection native; the compiler resolves the matching target types.
    platforms = (
        "platforms:\n"
        "  host:\n    triple: host\n    inherit-target-types: true\n"
        "  windows:\n    triple: x86_64-pc-windows-msvc\n"
        "    types:\n      - std::platform::Windows\n"
        "  linux:\n    triple: x86_64-unknown-linux-gnu\n"
        "    types:\n      - std::platform::Linux\n"
    )
    return ('version: "2026.12"\ncompiler: ' + json.dumps(compiler.resolve().as_posix(), ensure_ascii=False)
            + '\ndefault_target: ' + default_target + '\n' + platforms
            # The historical language/ABI test lane deliberately isolates
            # lowering from the state verifier; the proof lane opts in.
            + ('profiles:\n  debug:\n    optimization: O0\n    proofs: ' + ('true' if state_proofs else 'false') + '\n') + 'targets:\n')


def library_targets(libraries, repo):
    text = ""
    for name, kind in LIBRARY_TARGETS:
        if name in libraries:
            entry = json.dumps((repo / "libs" / name / "main.cb").as_posix())
            text += f"  {name}:\n    type: {kind}\n    entry: {entry}\n"
    return text


def library_requirements(source, host_windows=None):
    # Preserve the existing runner's registration policy and exact closure.
    libraries = set(re.findall(r"\binclude\s*<\s*(std|clib|windows|linux|amalgam)\s*>\s*;",
                               source.read_text(encoding="utf-8")))
    if host_windows is None:
        host_windows = os.name == "nt"
    if "amalgam" in libraries:
        libraries.add("std")
    if "std" in libraries:
        libraries.add("clib")
        libraries.add("windows" if host_windows else "linux")
    return libraries


def append_providers(manifest, repo):
    if os.name == "nt":
        # Built-in Windows packages and the CRT use the host SDK/toolchain
        # discovery, not a version-specific directory provider.
        provider = json.dumps((repo / "libraries").resolve().as_posix(), ensure_ascii=False)
        with manifest.open("a", encoding="utf-8") as out:
            out.write(f"providers:\n  - type: directory\n    path: {provider}\n")


def file_identity(path):
    stat = path.stat()
    return stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns


class SharedLibraries:
    """A private build-once cache for the exact common library closure.

    The cache belongs to one invocation, including any proof drill-down.
    Every consumer gets its own artifact copies and its own compiler shell.
    A failed preparation is a test infrastructure failure, never an expected
    program rejection or a retry against another provider.
    """
    def __init__(self, compiler, root, timeout, repo, batch=False):
        self.compiler = compiler.resolve()
        self.compiler_identity = file_identity(self.compiler)
        self.batch = batch
        self.compiler_digest = None
        if batch:
            with self.compiler.open("rb") as source:
                self.compiler_digest = hashlib.file_digest(source, "sha256").digest()
            if file_identity(self.compiler) != self.compiler_identity:
                raise TestError("compiler changed during this test invocation; rerun the tests")
        self.root = root
        self.root.mkdir()
        self.timeout = timeout
        self.repo = repo
        self.lock = Lock()
        self.entries = {}
        self.invalid = {}

    def source_identity(self, libraries):
        # The checkout must not change under a shared artifact. Include all
        # files of the registered project library roots, not just entry files.
        checksum = hashlib.sha256()
        for name in sorted(libraries):
            directory = self.repo / "libs" / name
            if not directory.is_dir():
                raise TestError(f"library source directory does not exist: {directory}")
            for path in sorted(directory.rglob("*")):
                if path.is_file():
                    checksum.update(path.relative_to(self.repo).as_posix().encode("utf-8") + b"\0")
                    with path.open("rb") as source:
                        checksum.update(hashlib.file_digest(source, "sha256").digest())
        # User-defined provider files can also influence the built library.
        # Record their file identities without repeatedly reading native archives.
        providers = self.repo / "libraries"
        if os.name == "nt" and providers.is_dir():
            for path in sorted(providers.rglob("*")):
                if path.is_file():
                    checksum.update(path.relative_to(self.repo).as_posix().encode("utf-8") + b"\0")
                    checksum.update(repr(file_identity(path)).encode("ascii") + b"\0")
                    if path.suffix.lower() in (".cb", ".cbi", ".h", ".hpp"):
                        with path.open("rb") as source:
                            checksum.update(hashlib.file_digest(source, "sha256").digest())
        return checksum.digest()

    def require_artifacts(self, output, libraries):
        extension = ".lib" if os.name == "nt" else ".a"
        for name, kind in LIBRARY_TARGETS:
            if name not in libraries:
                continue
            required = [output / (name + ".cbi")]
            if kind == "static":
                required.append(output / (name + extension))
            if any(not path.is_file() or path.stat().st_size == 0 for path in required):
                raise TestError(f"shared library preparation produced no complete artifact for {name}")

    def prepare(self, libraries):
        key = tuple(name for name, _ in LIBRARY_TARGETS if name in libraries)
        cache_key = (key, self.batch, self.compiler_digest)
        with self.lock:
            if cache_key in self.invalid:
                raise TestError(self.invalid[cache_key])
            future = self.entries.get(cache_key)
            builder = future is None
            if builder:
                future = Future()
                self.entries[cache_key] = future
        if builder:
            try:
                before = self.source_identity(libraries)
                if file_identity(self.compiler) != self.compiler_identity:
                    raise TestError("compiler changed during this test invocation; rerun the tests")
                work = self.root / "+".join(key)
                work.mkdir()
                manifest = work / "cinnabar.yaml"
                manifest.write_text(manifest_header(self.compiler, key[-1]) + library_targets(libraries, self.repo),
                                    encoding="utf-8")
                append_providers(manifest, self.repo)
                manifest_digest = hashlib.sha256(manifest.read_bytes()).digest()
                if self.batch:
                    # Batch preparation has the same exact ordered closure as
                    # the shell path, but never requires a daemon socket.
                    for name in key:
                        result = execute([str(self.compiler), "--batch", "build", str(manifest), name],
                                         work, self.timeout)
                        statuses = STATUS.findall(result.stdout)
                        if (result.returncode != 0 or not statuses or statuses[-1] != b"Build succeeded" or
                                b"Build failed" in result.stdout or b"dependency cycle" in result.stderr or
                                b"dependency build failed" in result.stderr):
                            raise TestError(f"shared library preparation failed for {', '.join(key)}\n{details(result)}")
                else:
                    command = [str(self.compiler), str(manifest)]
                    commands = "".join(f"build {name}\n" for name in key) + "exit\n"
                    result = execute(command, work, self.timeout, commands.encode("utf-8"))
                    completed = getattr(result, "command_results", [])
                    terminals = [STATUS.findall(item) for item in completed]
                    if (result.returncode != 0 or len(terminals) != len(key) or
                            any(not item or item[-1] != b"Build succeeded" for item in terminals) or
                            b"Build failed" in result.stdout or b"dependency cycle" in result.stderr):
                        raise TestError(f"shared library preparation failed for {', '.join(key)}\n{details(result)}")
                output = work / ".build" / "debug"
                try:
                    self.require_artifacts(output, libraries)
                except TestError as exc:
                    raise TestError(f"{exc}\n{details(result)}") from exc
                if (before != self.source_identity(libraries) or file_identity(self.compiler) != self.compiler_identity or
                        hashlib.sha256(manifest.read_bytes()).digest() != manifest_digest):
                    raise TestError("compiler or project libraries changed during preparation; rerun the tests")
                future.set_result((output, (before, manifest_digest), None))
            except (TestError, OSError) as exc:
                # The same failed preparation applies to every case in this
                # closure; preserve its diagnostics, do not build repeatedly.
                future.set_result((None, None, str(exc)))
            except BaseException as exc:
                future.set_exception(exc)
                raise
        output, identity, error = future.result()
        if error is not None:
            raise TestError(error)
        try:
            if (file_identity(self.compiler) != self.compiler_identity or self.source_identity(libraries) != identity[0] or
                    hashlib.sha256((output.parent.parent / "cinnabar.yaml").read_bytes()).digest() != identity[1]):
                raise TestError("compiler or project libraries changed during this test invocation; rerun the tests")
            self.require_artifacts(output, libraries)
        except (TestError, OSError) as exc:
            with self.lock:
                self.invalid.setdefault(cache_key, str(exc))
            raise TestError(str(exc)) from exc
        with self.lock:
            if cache_key in self.invalid:
                raise TestError(self.invalid[cache_key])
        return output

    def materialize(self, libraries, work):
        # Source-only contracts retain their original per-case project
        # registration. Only common native libraries justify this cache.
        if not (libraries - {"clib"}):
            return None
        output = self.prepare(libraries)
        private = work / ".test-libraries"
        shutil.copytree(output, private)
        return private


def run_case(compiler, case, work, timeout, shared_libraries=None, batch=False, residents=None, state_proofs=False):
    label, source, kind, expected = case[:4]
    state_proofs = state_proofs or (len(case) > 8 and case[8])
    if state_proofs:
        shared_libraries = None  # never satisfy a proof fixture from unchecked shared archives
    semantic = kind in ("check", "reject")
    terminal_expected = b"Check failed" if kind == "reject" else b"Check succeeded" if semantic else b"Build succeeded"
    output = work / ".build" / "debug" / ("program.exe" if os.name == "nt" else "program")
    manifest = work / "cinnabar.yaml"
    repo = ROOT.parent
    libraries = library_requirements(source)
    fixture = source.parent / "libraries.json"
    private_libraries = None
    if shared_libraries is not None and not fixture.is_file():
        private_libraries = shared_libraries.materialize(libraries, work)
    manifest.write_text(manifest_header(compiler, "program", state_proofs) +
        '  program:\n    type: executable\n    entry: ' + json.dumps(source.resolve().as_posix(), ensure_ascii=False) + '\n',
        encoding="utf-8")
    if len(case) > 6 and case[6]:
        with manifest.open("a", encoding="utf-8") as out:
            out.write("    source-paths:\n")
            for path in case[6]:
                out.write("      - " + json.dumps(path.as_posix(), ensure_ascii=False) + "\n")
    with manifest.open("a", encoding="utf-8") as out:
        if private_libraries is not None:
            out.write("    library-paths:\n      - " + json.dumps(private_libraries.as_posix(), ensure_ascii=False) + "\n")
        # A source-only clib target remains a source contract, exactly as
        # before. Common native targets instead use the verified CBI copies.
        registered = libraries if private_libraries is None else libraries & {"clib"}
        out.write(library_targets(registered, repo))
    # A fixture may declare its own project libraries. It remains fully
    # isolated and never sees the common cache's provider directory.
    if fixture.is_file():
        with manifest.open("a", encoding="utf-8") as out:
            for name, definition in json.loads(fixture.read_text(encoding="utf-8")).items():
                entry = json.dumps((source.parent / definition["entry"]).resolve().as_posix())
                out.write(f"  {name}:\n    type: {definition['type']}\n    entry: {entry}\n")
    append_providers(manifest, repo)

    # Custom fixture libraries retain the interactive manifest coverage. Their
    # registration/build behavior is part of the test; never fall back to the
    # shell after a batch failure.
    batch = batch and not fixture.is_file()
    if batch:
        command = [str(compiler), "--batch", "check" if semantic else "build",
                   str(manifest), "program"]
        if residents is None:
            result = execute(command, work, timeout)
        else:
            try:
                result = residents.execute(command, timeout)
            except (OSError, RuntimeError) as exc:
                raise TestError(f"could not complete resident batch {command!r}: {exc}") from exc
    else:
        command = [str(compiler), str(manifest)]
        result = execute(command, work, timeout, b"check program\nexit\n" if semantic else b"build program\nexit\n")
    # Reject results if the shared source/compiler changed while this case
    # was compiling. The private copy may otherwise represent a stale build.
    if private_libraries is not None:
        shared_libraries.prepare(libraries)
    context = f"command: {command!r}\n{details(result)}"
    if batch:
        # The one-shot command returns the selected target's actual result.
        # Exit 2 (including dependency failure), cancellation and crashes must
        # never be mistaken for an expected source diagnostic.
        expected_code = 1 if kind == "reject" else 0
        terminal = terminal_expected
        statuses = STATUS.findall(result.stdout)
        if (result.returncode != expected_code or not statuses or statuses[-1] != terminal or
                b"dependency check failed:" in result.stderr):
            raise TestError(f"unexpected batch compilation result (expected exit {expected_code})\n{context}")
        if semantic and output.exists():
            raise TestError(f"batch check unexpectedly produced an executable\n{context}")
    else:
        # Do not let a dependency diagnostic satisfy a negative program test.
        startup, marker, _ = result.stdout.partition(b"[startup] Opening selected target")
        if not marker:
            startup, marker, _ = result.stdout.partition(b"[startup] Opening default target")
        if (b"dependency check failed:" in result.stderr or
                (marker and (b"Build failed" in startup or b"dependency cycle" in result.stderr))):
            raise TestError(f"library startup failed\n{context}")
        # Libraries are now built asynchronously after the startup announcement.
        dependency_failures = re.findall(rb"\[([^\]\r\n]+)\] Build failed", result.stdout)
        if any(name != b"program" for name in dependency_failures):
            raise TestError(f"library startup failed\n{context}")
        completed = getattr(result, "command_results", None)
        if completed:
            statuses = STATUS.findall(completed[-1])
            if not statuses:
                raise TestError(f"missing terminal compilation status\n{context}")
            terminal = statuses[-1]
            if terminal != terminal_expected:
                raise TestError(f"unexpected terminal compilation status {terminal!r}\n{context}")
    if kind == "reject":
        if not batch and (result.returncode != 0 or b"Check failed" not in result.stdout):
            raise TestError(f"expected diagnostic failure from check\n{context}")
        diagnostics = getattr(result, "command_results", [result.stdout])[-1]
        if output.exists():
            raise TestError(f"rejected check produced an executable\n{context}")
        possibilities = expected if isinstance(expected, list) else [expected]
        def matches(spec):
            spec = {"code": spec} if isinstance(spec, str) else spec
            errors = list(re.finditer(rb"(?m)^([^\r\n]*?)error (CAT[0-9]+):([^\r\n]*)", diagnostics))
            for i, error in enumerate(errors):
                if error[2] != spec["code"].encode() or spec.get("message", "").encode() not in error[3]:
                    continue
                if "line" in spec and not re.search(re.escape(source.name.encode()) + rb"\(" + str(spec["line"]).encode() + rb",\d+\):\s*$", error[1]):
                    continue
                end = errors[i + 1].start() if i + 1 < len(errors) else len(diagnostics)
                notes = re.findall(rb"(?m)^(?:[^\r\n]*?: (?:note|help):|\s*= (?:note|help):)[^\r\n]*", diagnostics[error.end():end])
                detail = b"\n".join(notes)
                if all(text.encode() in detail for text in spec.get("contains", [])) and all(text.encode() not in error[3] + detail for text in spec.get("excludes", [])):
                    return True
            return False
        if not any(matches(spec) for spec in possibilities):
            raise TestError(f"expected diagnostic {expected!r}\n{context}")
        return
    if kind == "check":
        if result.returncode != 0 or b"Check succeeded" not in result.stdout or output.exists():
            raise TestError(f"semantic check failed or produced an executable\n{context}")
        return
    if fixture.is_file() and (b"Build failed" in result.stdout or b"dependency cycle" in result.stderr):
        raise TestError(f"library startup failed\n{context}")
    if result.returncode != 0 or b"Build succeeded" not in result.stdout or not output.is_file():
        raise TestError(f"compilation failed or produced no executable\n{context}")
    if kind == "run":
        result = execute([str(output)], work, timeout)
        context = f"command: {[str(output)]!r}\n{details(result)}"
        if result.returncode != expected["exit"]:
            raise TestError(f"expected exit {expected['exit']}\n{context}")
        for stream in ("stdout", "stderr"):
            if stream in expected and normalized_output(getattr(result, stream)) != normalized_output(expected[stream].encode("utf-8")):
                raise TestError(f"unexpected {stream}; expected {expected[stream]!r}\n{context}")


def run_worker(compiler, case, work, timeout, shared_libraries=None, batch=False, residents=None, state_proofs=False):
    proof_options = {"state_proofs": True} if state_proofs else {}
    try:
        work.mkdir()
        if residents is not None:
            run_case(compiler, case, work, timeout, shared_libraries, batch=True, residents=residents, **proof_options)
        elif batch:
            run_case(compiler, case, work, timeout, shared_libraries, batch=True, **proof_options)
        elif shared_libraries is None:
            run_case(compiler, case, work, timeout, **proof_options)
        else:
            run_case(compiler, case, work, timeout, shared_libraries, **proof_options)
        return None
    except (TestError, OSError) as exc:
        return str(exc)


def run_cases(compiler, cases, root, timeout, jobs, failed_ids=None, shared_libraries=None, batch=False, resident=False, state_proofs=False):
    failures = 0
    # Numbered top-level groups form execution stages. Finish a stage before
    # scheduling the next one, while keeping independent cases parallel.
    stages = {}
    for index, case in enumerate(cases):
        top = case[0].split("/", 1)[0]
        stage = top if re.fullmatch(r"[0-9]{2}_.+", top) else ""
        stages.setdefault(stage, []).append((index, case))
    with (Residents(compiler, root) if resident else nullcontext()) as residents, \
            ThreadPoolExecutor(max_workers=min(jobs, len(cases))) as pool:
        for stage in sorted(stages):
            pending = {pool.submit(run_worker, compiler, case, root / str(index), timeout, shared_libraries, batch, residents, state_proofs): case[0]
                       for index, case in stages[stage]}
            for future in as_completed(pending):
                label = pending[future]
                error = future.result()
                if error is None:
                    print(f"PASS {label}", flush=True)
                else:
                    failures += 1
                    if failed_ids is not None:
                        failed_ids.add(label)
                    print(f"FAIL {label}: {error}", file=sys.stderr, flush=True)
    return failures


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--list", action="store_true", help="list selected test IDs without running")
    parser.add_argument("--conformance-only", action="store_true", help="exclude implementation regressions and draft expectations")
    parser.add_argument("--include-drafts", action="store_true", help="also run unresolved draft expectations")
    parser.add_argument("--compiler", type=Path, help="path to compiler executable")
    parser.add_argument("--quick", action="store_true", help="run reviewed smoke witnesses; drill down on failed claims")
    parser.add_argument("--proof", help="select all tests mapped to one reviewed claim ID")
    parser.add_argument("--proof-report", action="store_true", help="report reviewed claim coverage and unmapped tests, then exit")
    parser.add_argument("--require-proofs", action="store_true", help="fail if any selected conformance test has no reviewed claim (audit only without --compiler)")
    parser.add_argument("--spec", type=Path, help="Cinnabar repository or docs/spec directory for provision-anchor validation")
    parser.add_argument("--suite", help="suite or stage path relative to tests (use . for all stages)")
    parser.add_argument("--test", help="full test ID, relative to tests")
    parser.add_argument("--timeout", type=float, default=30, help="seconds per compiler or program invocation")
    parser.add_argument("-j", "--jobs", type=int, default=8,
                        help="concurrent tests (default: 8; 1 for serial execution)")
    parser.add_argument("--library-cache", action="store_true",
                        help="opt in to a private per-invocation cache of common native project libraries")
    parser.add_argument("--batch", action="store_true",
                        help="opt in to one-shot compilation; custom library fixtures retain the manifest shell")
    parser.add_argument("--resident", action="store_true",
                        help="opt in to bounded persistent batch compiler workers (fresh session per case)")
    parser.add_argument("--state-proofs", action="store_true",
                        help="audit the existing suites with static state verification enabled")
    args = parser.parse_args(argv)
    if args.state_proofs and args.library_cache:
        parser.error("--state-proofs requires source library verification, not --library-cache")
    if args.resident:
        args.batch = True
    worker_options = {"resident": True} if args.resident else {}
    if args.state_proofs:
        worker_options["state_proofs"] = True
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not 0 < args.timeout < float("inf"):
        parser.error("--timeout must be a positive finite number")
    if not args.list and not args.proof_report and not args.require_proofs and args.compiler is None:
        parser.error("--compiler is required unless --list is used")
    try:
        cases = load_suites(ROOT)
        catalog = proofs.load_claims(ROOT / "proofs.toml", cases)
        adjacent_spec = ROOT.parent.parent / "Cinnabar"
        spec = args.spec or (adjacent_spec if (adjacent_spec / "docs/spec/sections").is_dir() else None)
        if spec is not None:
            proofs.validate_anchors(catalog, spec)
        if args.proof:
            if args.proof not in catalog:
                raise TestError(f"unknown proof claim: {args.proof}")
            cases = [case for case in cases if args.proof in proofs.case_claims(case)]
        if args.suite is not None:
            if args.suite != ".":
                prefix = args.suite.rstrip("/") + "/"
                cases = [c for c in cases if c[0].startswith(prefix)]
        if args.test is not None:
            exact = [c for c in cases if c[0] == args.test]
            if exact:
                cases = exact
            else:
                cases = [c for c in cases if c[0].endswith("/" + args.test)]
                if len(cases) > 1:
                    raise TestError("ambiguous test ID; use its full staged path")
        if not cases:
            raise TestError("no tests found or selected")
        if args.conformance_only:
            cases = [case for case in cases if case[5] == "conformance"]
        if args.require_proofs:
            unmapped = [case[0] for case in cases if case[5] == "conformance" and not proofs.case_claims(case)]
            if unmapped:
                proofs.report(cases, catalog)
                for label in unmapped:
                    print(f"UNMAPPED {label}", file=sys.stderr)
                raise TestError(f"{len(unmapped)} selected conformance tests lack reviewed claims")
            if spec is None:
                raise TestError("strict proof audit requires provision-anchor validation; pass --spec")
        if args.proof_report or (args.require_proofs and args.compiler is None and not args.list):
            proofs.report(cases, catalog)
            if spec is None:
                print("Provision anchors not verified; pass --spec <Cinnabar repository>.")
            return 0
        if args.list and not args.quick:
            for case in cases:
                print(case[0])
            return 0
        selected = cases
        cases = []
        for case in selected:
            if case[5] == "draft" and not args.include_drafts:
                if not args.list:
                    print(f"SKIP {case[0]}: unresolved draft expectation (use --include-drafts)")
            elif case[4] and sys.platform not in case[4]:
                if not args.list:
                    print(f"SKIP {case[0]}: requires {', '.join(case[4])}")
            else:
                cases.append(case)
        skipped = len(selected) - len(cases)
        if args.quick:
            eligible = cases
            cases, missing = proofs.select_quick(eligible, catalog)
            if not args.list:
                proofs.report(eligible, catalog)
                if spec is None:
                    print("Provision anchors not verified; pass --spec <Cinnabar repository>.")
                for key, ids in missing.items():
                    print(f"INCOMPLETE {key}: witnesses excluded by selection/platform: {', '.join(ids)}")
                print(f"Quick: {len(cases)} smoke witnesses of {len(eligible)} eligible tests; "
                      "full suite remains required.")
            if missing and args.list:
                for key, ids in missing.items():
                    print(f"INCOMPLETE {key}: {', '.join(ids)}", file=sys.stderr)
            if not cases:
                raise TestError("no reviewed quick witnesses in selection")
            if args.list:
                for case in cases:
                    print(case[0])
                return 1 if missing else 0
        if not cases:
            print(f"0 passed, 0 failed, {skipped} skipped")
            return 0
        compiler = Path(shutil.which(str(args.compiler)) or args.compiler).resolve()
        if not compiler.is_file():
            raise TestError(f"compiler does not exist: {compiler}")
        with tempfile.TemporaryDirectory(prefix="crucible-tests-") as temp:
            cache = SharedLibraries(compiler, Path(temp) / "libraries", args.timeout, ROOT.parent, batch=args.batch) if args.library_cache else None
            if args.quick:
                failed_ids = set()
                smoke_root = Path(temp) / "smoke"
                smoke_root.mkdir()
                failures = run_cases(compiler, cases, smoke_root, args.timeout, args.jobs, failed_ids, cache, batch=args.batch, **worker_options)
                if failed_ids:
                    failed_claims, finer = proofs.drill_down(eligible, cases, failed_ids)
                    for key in sorted(failed_claims):
                        print(f"DRILL {key} [{catalog[key].anchor}]: {catalog[key].guarantee}", flush=True)
                    print(f"Running {len(finer)} additional mapped tests", flush=True)
                    if finer:
                        detail_root = Path(temp) / "detail"
                        detail_root.mkdir()
                        failures += run_cases(compiler, finer, detail_root, args.timeout, args.jobs, shared_libraries=cache, batch=args.batch, **worker_options)
                        cases = cases + finer
                skipped += len(eligible) - len(cases)
                if missing:
                    print("Quick evidence incomplete; run a full suite or --proof selection.")
            else:
                failures = run_cases(compiler, cases, Path(temp), args.timeout, args.jobs, shared_libraries=cache, batch=args.batch, **worker_options)
        print(f"{len(cases) - failures} passed, {failures} failed, {skipped} skipped")
        return 1 if failures or (args.quick and missing) else 0
    except (TestError, proofs.ProofError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
