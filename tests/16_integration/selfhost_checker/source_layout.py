"""Reject handwritten native source files exceeding the 500-line limit."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[3]
tracked = subprocess.check_output(["git", "ls-files", "-z", "--", "src"], cwd=root)
too_large = []
for name in tracked.decode("utf-8").split("\0"):
    if not name or Path(name).suffix not in (".cb", ".py"):
        continue
    size = len((root / name).read_bytes().splitlines())
    if size > 500:
        too_large.append((name, size))
if too_large:
    raise SystemExit("\n".join(f"{path}: {count} lines (limit 500)" for path, count in too_large))
print("PASS native source layout (tracked handwritten files <= 500 lines)")
