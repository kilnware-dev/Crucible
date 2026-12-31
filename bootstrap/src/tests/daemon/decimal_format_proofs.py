"""Verify the bounded inline decimal formatter in its actual source provider."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
repo = Path(__file__).resolve().parents[4]
platforms = {"linux": "Linux", "win32": "Windows"}
if sys.platform not in platforms:
    raise SystemExit("decimal format proof fixture requires Linux or Windows")

symbolic = """include <std>;
import <std::numbers>;
import <std::string_view>;
fn main(i32 argc, char** argv) -> i32 {
    u128 magnitude = ((u128)(u64)argc << 96) | (u128)(u64)argc;
    std::decimal_text words = std::format(magnitude);
    if (words.view().size() == 0) { return 1; }
    char first = words.view().data()[0];
    if (first < '0' || first > '9') { return 2; }
    return 0;
}
"""
append = """include <std>;
import <std::numbers>;
import <std::string>;
import <std::error>;
fn main(i32 argc, char** argv) -> i32 {
    std::decimal_text words=std::format(NUMBER);
    std::string message;
    @message.append(words.view().data(), words.view().size()) ?? { case void: yield; default: return 0; };
    if (message.size()==0) { return 1; }
    return 0;
}
"""

invalid = """include <std>;
import <std::numbers>;
import <std::string_view>;
fn main(i32 argc, char** argv) -> i32 {
    std::decimal_text words = std::format((u128)123);
    return (i32)words.view().data()[40];
}
"""
manifest = """version: "2026.12"
defaults:
  profile: checked
  platform: host
platforms:
  host:
    triple: host
    types:
      - std::platform::{platform}
profiles:
  checked:
    proofs: true
    optimization: O0
providers:
  - type: directory
    path: {provider}
targets:
  app:
    type: executable
    entry: main.cb
"""
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root / "cinnabar.yaml").write_text(manifest.format(
        platform=platforms[sys.platform], provider=json.dumps((repo / "libs").as_posix())), encoding="utf-8")
    fixtures = {
        "boundaries": (repo / "tests/15_library/formatting/decimal_text.cb").read_text(encoding="utf-8"),
        "runtime magnitude": symbolic,
        "runtime native-width append": append.replace("NUMBER", "argc"),
        "runtime full-width append": append.replace("NUMBER", "((u128)(u64)argc << 96) | (u128)(u64)argc"),
    }
    artifact = root / ".build/checked" / ("app.exe" if sys.platform == "win32" else "app")
    for name, source in fixtures.items():
        (root / "main.cb").write_text(source, encoding="utf-8")
        built = subprocess.run([compiler, "--batch", "build", "cinnabar.yaml", "app"],
                               cwd=root, capture_output=True, text=True, timeout=60)
        assert built.returncode == 0, (name, built)
        for arguments in ([], ["one", "two"]):
            ran = subprocess.run([artifact, *arguments], cwd=root, capture_output=True, timeout=10)
            assert ran.returncode == 0, (name, ran)
    (root / "main.cb").write_text(invalid, encoding="utf-8")
    rejected = subprocess.run([compiler, "--batch", "check", "cinnabar.yaml", "app"],
                              cwd=root, capture_output=True, text=True, timeout=60)
    assert rejected.returncode != 0 and "pointer offset is outside the proven region" in rejected.stdout + rejected.stderr, rejected
print("PASS proof-enabled full-width decimal values, runtime magnitude and inline array boundary")
