"""The version query is independent of project configuration and daemon startup."""
import pathlib
import subprocess
import sys
import tempfile

executable = pathlib.Path(sys.argv[1]).resolve()
release = sys.argv[2]
expected = f"Crucible {release}\n"
with tempfile.TemporaryDirectory(prefix="crucible-version-") as directory:
    root = pathlib.Path(directory)
    for flag in ("--version", "-v"):
        result = subprocess.run([executable, flag], cwd=root, stdin=subprocess.DEVNULL,
                                capture_output=True, text=True, timeout=5)
        assert result.returncode == 0, (result.stdout, result.stderr)
        assert result.stdout == expected and not result.stderr, (result.stdout, result.stderr)
        assert not list(root.iterdir()), "version query created project files"

        extra = subprocess.run([executable, flag, "cinnabar.yaml"], cwd=root,
                               stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=5)
        assert extra.returncode == 2 and flag in extra.stderr and not extra.stdout, (extra.stdout, extra.stderr)
        assert not list(root.iterdir()), "invalid version usage created project files"

    help_result = subprocess.run([executable, "--help"], cwd=root, stdin=subprocess.DEVNULL,
                                 capture_output=True, text=True, timeout=5)
    assert help_result.returncode == 0 and not help_result.stderr, help_result
    for text in ("Usage:", "--batch build", "--editor", "--version", "-v", "help <command>", "Examples:"):
        assert text in help_result.stdout, help_result.stdout
    assert not list(root.iterdir()), "help query created project files"
