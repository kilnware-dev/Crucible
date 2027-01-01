"""Embed the validated conformance catalog and exact fixture source bytes."""
import argparse
import json
from pathlib import Path

from run import ROOT, load_suites, library_requirements


def cpp_bytes(data):
    # Fixed-width octal escapes preserve arbitrary source bytes, including NUL,
    # regardless of the C++ compiler's execution character-set setting.
    def escape(byte):
        if byte == 34:
            return '\\"'
        if byte == 92:
            return '\\\\'
        if 32 <= byte < 127:
            return chr(byte)
        return f"\\{byte:03o}"
    return ' '.join('"' + ''.join(map(escape, data[i:i+1024])) + '"'
                    for i in range(0, len(data), 1024)) or '""'


def view(data):
    return f'std::string_view({cpp_bytes(data)}, {len(data)})'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    root = ROOT.parent
    records = []
    for label, source, kind, expected, platforms, basis, source_paths, _, state_proof in load_suites(ROOT):
        fixture = source.parent / 'libraries.json'
        custom = json.loads(fixture.read_text(encoding='utf-8')) if fixture.is_file() else {}
        records.append(dict(id=label, source=source.relative_to(root).as_posix(), kind=kind,
                            expected=expected, platforms=platforms, basis=basis, state_proof=state_proof,
                            source_paths=[p.relative_to(root).as_posix() for p in source_paths],
                            linux_libraries=sorted(library_requirements(source, host_windows=False)),
                            windows_libraries=sorted(library_requirements(source, host_windows=True)),
                            custom=custom))
    files = []
    # Only fixture and compiler/library source files. Build products, private
    # files and rendered outputs are never embedded in the test executable.
    allowed = {'.cb', '.c', '.cpp', '.h', '.hpp'}
    for directory in ('tests', 'src', 'libs'):
        for path in sorted((root / directory).rglob('*')):
            relative = path.relative_to(root)
            if any(part.startswith('.') or part == '__pycache__' for part in relative.parts):
                continue
            if path.is_file() and (path.suffix in allowed or path.name == 'libraries.json'):
                if path.is_symlink() or not path.resolve().is_relative_to(root):
                    raise RuntimeError(f'fixture escapes repository: {path}')
                files.append((relative.as_posix(), path.read_bytes()))
    lines = ['// Generated from suite.toml and fixture sources. Do not edit.', '#pragma once', '#include <string_view>',
             'struct ConformanceSource { std::string_view path, contents; };',
             'inline constexpr std::string_view conformance_catalog[] = {']
    for record in records:
        lines.append('    ' + view(json.dumps(record, ensure_ascii=True, separators=(',', ':')).encode()) + ',')
    lines += ['};', 'inline constexpr ConformanceSource conformance_sources[] = {']
    lines += ['    {' + view(path.encode()) + ', ' + view(data) + '},' for path, data in files]
    lines += ['};', '']
    text = '\n'.join(lines).encode()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if not args.output.is_file() or args.output.read_bytes() != text:
        temporary = args.output.with_suffix('.tmp')
        temporary.write_bytes(text)
        temporary.replace(args.output)


if __name__ == '__main__':
    main()
