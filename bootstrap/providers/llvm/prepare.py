"""Build an explicit optional LLVM 22.1.8 provider and native object compiler.

This is setup only; the resulting compiler invokes LLVM in-process.
"""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys

repo = Path(__file__).resolve().parents[3]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--bootstrap", required=True, type=Path)
parser.add_argument("--native-library", required=True, type=Path)
parser.add_argument("--runtime-library", type=Path)
parser.add_argument("--provider-root", action="append", default=[], type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()


def existing_file(path):
    result = path.resolve(strict=True)
    if not result.is_file():
        parser.error(f"not a regular input file: {result}")
    return result


def scalar(value):
    text = str(value)
    if any(c in text for c in "\n\r\0"):
        parser.error("manifest values cannot contain line breaks or NUL")
    return "'" + text.replace("'", "''") + "'"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def build(manifest, target):
    subprocess.run([bootstrap, "--batch", "build", manifest, target],
                   cwd=manifest.parent, check=True)


bootstrap = existing_file(args.bootstrap)
native = existing_file(args.native_library)
runtime = existing_file(args.runtime_library) if args.runtime_library else None
roots = [path.resolve(strict=True) for path in args.provider_root]
for path in roots:
    if not path.is_dir():
        parser.error(f"not a provider directory: {path}")
output = args.output.resolve()
output.mkdir(parents=True, exist_ok=False)
inputs = {path: digest(path) for path in (bootstrap, native, runtime) if path is not None}
base = '''version: "2026.12"
project:
  name: NativeLLVMObject
defaults:
  platform: host
  profile: debug
platforms:
  host:
    triple: host
    inherit-target-types: true
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
profiles:
  debug:
    optimization: O0
    tests: true
'''
provider = output / "provider.yaml"
provider.write_text(base + f"""output-directory: {scalar(output / "provider")}
targets:
  llvm:
    type: interface
    entry: {scalar(repo / "libs/llvm/main.cb")}
    native-library: {scalar(native)}
""" + (f"    runtime-library: {scalar(runtime)}\n" if runtime else ""), encoding="utf-8")
build(provider, "llvm")
cbi = output / "provider/debug/llvm.cbi"
if not cbi.is_file():
    raise RuntimeError(f"provider did not produce expected CBI: {cbi}")

manifest = output / "compiler.yaml"
providers = "providers:\n" + "".join(
    f"  - type: directory\n    path: {scalar(path)}\n"
    for path in [cbi.parent, repo / "libraries", *roots]
)
manifest.write_text(base + f"""output-directory: {scalar(output / "build")}
""" + providers + f"""targets:
  clib:
    type: interface
    entry: {scalar(repo / "libs/clib/main.cb")}
  windows:
    type: static
    entry: {scalar(repo / "libs/windows/main.cb")}
  std:
    type: static
    entry: {scalar(repo / "libs/std/main.cb")}
  test:
    type: interface
    entry: {scalar(repo / "libs/test/main.cb")}
  crucible:
    type: executable
    entry: {scalar(repo / "src/object_main.cb")}
    source-paths:
      - {scalar(repo / "src")}
  object_proof:
    type: executable
    entry: {scalar(repo / "tests/16_integration/selfhost_checker/object_provider.cb")}
    source-paths:
      - {scalar(repo / "src")}
""", encoding="utf-8")
build(manifest, "crucible")
build(manifest, "object_proof")
for path, expected in inputs.items():
    if digest(path) != expected:
        raise RuntimeError(f"input changed during provider preparation: {path}")
if runtime:
    companion = output / "build/debug" / runtime.name
    if not companion.is_file() or digest(companion) != inputs[runtime]:
        raise RuntimeError(f"runtime companion missing or different: {companion}")
(output / "inputs.sha256").write_text(
    "".join(f"{value}  {path}\n" for path, value in inputs.items()), encoding="utf-8")
print(output / "build/debug")
