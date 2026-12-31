"""The version query is independent of project configuration and daemon startup."""
import pathlib
import subprocess
import sys
import tempfile

executable = pathlib.Path(sys.argv[1]).resolve()
release = sys.argv[2]
expected = (
    f"Crucible {release}\n"
    "Cinnabar edition 12-2026\n"
    "CBI format: CINNABAR-CBI-8\n"
)
with tempfile.TemporaryDirectory(prefix="crucible-version-") as directory:
    root = pathlib.Path(directory)
    result = subprocess.run([executable, "--version"], cwd=root, stdin=subprocess.DEVNULL,
                            capture_output=True, text=True, timeout=5)
    assert result.returncode == 0, (result.stdout, result.stderr)
    assert result.stdout == expected and not result.stderr, (result.stdout, result.stderr)
    assert not list(root.iterdir()), "version query created project files"

    result = subprocess.run([executable, "--version", "cinnabar.yaml"], cwd=root,
                            stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=5)
    assert result.returncode == 2 and "--version" in result.stderr, (result.stdout, result.stderr)

    help_result = subprocess.run([executable, "--help"], cwd=root, stdin=subprocess.DEVNULL,
                                 capture_output=True, text=True, timeout=5)
    assert help_result.returncode == 0 and not help_result.stderr, help_result
    for text in ("Usage:", "--batch build", "--editor", "help <command>", "Examples:"):
        assert text in help_result.stdout, help_result.stdout
    assert not list(root.iterdir()), "help query created project files"
