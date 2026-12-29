#!/usr/bin/env python3
"""Measure full x64 PE/COFF linking with many small native object files."""

import argparse
import json
from pathlib import Path
import statistics
import struct
import subprocess
import tempfile
import time


# Minimal AMD64 COFF test objects. Values are synthetic; no production binary
# emitter is being replaced by this format fixture.
AMD64 = 0x8664
REL32 = 0x0004
TEXT_FLAGS = 0x60500020
FUNCTION_BYTES = 128


def symbol(name, value, section):
    return struct.pack("<8sIhHBB", name.encode(), value, section, 0x20, 2, 0)


def write_object(path, index, count, edited=False):
    code = bytearray(b"\x90" * FUNCTION_BYTES)
    code[:5] = b"\xb8" + struct.pack("<I", index + int(edited))
    relocation = b""
    symbols = symbol(f"f{index:06d}", 0, 1)
    if index + 1 < count:
        code[5:10] = b"\xe8\x00\x00\x00\x00"
        relocation = struct.pack("<IIH", 6, 1, REL32)
        symbols += symbol(f"f{index + 1:06d}", 0, 0)
        code[10] = 0xC3
    else:
        code[5] = 0xC3
    raw_offset = 60
    relocation_offset = raw_offset + len(code)
    symbol_offset = relocation_offset + len(relocation)
    header = struct.pack("<HHIIIHH", AMD64, 1, 0, symbol_offset, len(symbols) // 18, 0, 0)
    section = struct.pack(
        "<8sIIIIIIHHI", b".text", 0, 0, len(code), raw_offset,
        relocation_offset if relocation else 0, 0, bool(relocation), 0, TEXT_FLAGS
    )
    path.write_bytes(header + section + code + relocation + symbols + struct.pack("<I", 4))


def timed(command, directory):
    started = time.perf_counter()
    result = subprocess.run(command, cwd=directory, capture_output=True, check=False)
    if result.returncode:
        raise RuntimeError(f"{command[:4]} {result.returncode}: {result.stderr.decode()[-1500:]}")
    return (time.perf_counter() - started) * 1000


def verify_pe(path, count):
    # Verify the edited literal and every linked REL32, without executing the PE.
    raw = path.read_bytes()
    pe = struct.unpack_from("<I", raw, 0x3C)[0]
    assert raw[pe:pe + 4] == b"PE\0\0"
    machine, sections, _, _, _, optional, _ = struct.unpack_from("<HHIIIHH", raw, pe + 4)
    assert machine == AMD64
    address = struct.unpack_from("<I", raw, pe + 24 + 16)[0]
    ranges = []
    for index in range(sections):
        _, _, rva, size, offset, *_ = struct.unpack_from(
            "<8sIIIIIIHHI", raw, pe + 24 + optional + 40 * index
        )
        ranges.append((rva, rva + size, offset))

    def file_offset(rva):
        for lo, hi, pointer in ranges:
            if lo <= rva < hi:
                return pointer + rva - lo
        raise AssertionError(f"bad RVA {rva}")

    seen = set()
    for index in range(count):
        offset = file_offset(address)
        assert address not in seen
        seen.add(address)
        assert raw[offset] == 0xB8
        assert struct.unpack_from("<I", raw, offset + 1)[0] == index + (index == count // 2)
        if index + 1 < count:
            assert raw[offset + 5] == 0xE8 and raw[offset + 10] == 0xC3
            address += 10 + struct.unpack_from("<i", raw, offset + 6)[0]
        else:
            assert raw[offset + 5] == 0xC3
    assert len(seen) == count


def benchmark(root, args, count):
    directory = root / f"n{count}"
    directory.mkdir()
    files = [f"f{index:06d}.obj" for index in range(count)]
    for index, filename in enumerate(files):
        write_object(directory / filename, index, count)
    (directory / "objects.rsp").write_text("\n".join(files), encoding="utf-8")
    base = [
        args.lld_link, "/machine:x64", "/subsystem:console", "/entry:f000000", "/nodefaultlib",
        "/opt:noref", "/opt:noicf", "/nologo", "/out:app.exe",
    ]
    archive_ms = timed([args.llvm_ar, "rcs", "--format=coff", "all.lib", "@objects.rsp"], directory)
    row = {"functions": count, "archive_creation_ms": round(archive_ms, 2)}
    for kind, inputs in (("loose", ["@objects.rsp"]), ("archive", ["/wholearchive:all.lib"])):
        for threads in (1, 8):
            command = base + [f"/threads:{threads}"] + inputs
            timed(command, directory)  # Warmup, not part of the median.
            samples = [timed(command, directory) for _ in range(5)]
            row[f"{kind}_threads_{threads}_median_ms"] = round(statistics.median(samples), 2)
    changed = files[count // 2]
    write_object(directory / changed, count // 2, count, edited=True)
    update = timed([args.llvm_ar, "r", "--format=coff", "all.lib", changed], directory)
    relink = base + ["/threads:8", "/wholearchive:all.lib"]
    row["archive_single_member_update_ms"] = round(update, 2)
    row["archive_edit_link_ms"] = round(statistics.median([timed(relink, directory) for _ in range(5)]), 2)
    executable = directory / "app.exe"
    verify_pe(executable, count)
    row["final_exe_bytes"] = executable.stat().st_size
    row["relocations_verified"] = count - 1
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lld-link", default="lld-link")
    parser.add_argument("--llvm-ar", default="llvm-ar")
    parser.add_argument("--output-dir", help="Parent directory for generated benchmark objects and results")
    args = parser.parse_args()
    parent = Path(args.output_dir).resolve() if args.output_dir else Path(tempfile.gettempdir())
    parent.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix="crucible-ttt-coff-", dir=parent))
    results = []
    for count in (128, 1000, 10000):
        row = benchmark(root, args, count)
        results.append(row)
        print(json.dumps(row), flush=True)
    report = root / "results.json"
    report.write_text(json.dumps(results, indent=2), encoding="utf-8")
    print("report", report)


if __name__ == "__main__":
    main()
