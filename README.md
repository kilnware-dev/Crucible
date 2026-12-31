# Crucible

Crucible is the compiler and development toolchain for [Cinnabar](https://github.com/kilnware-dev/Cinnabar).

Its goal is to reduce the time between changing a program and being able to test it. Rather than starting a new compiler for every build, Crucible maintains an active workspace, tracks changes, and performs compilation in the background.

## Features

- Native code generation through LLVM.
- Persistent workspace sessions with background compilation and artifact reuse.
- An interactive workspace terminal for building, testing, running, and inspecting targets.
- Language Server Protocol (LSP) and Model Context Protocol (MCP) integration.
- Cinnabar Binary Interfaces (CBI), a language-neutral format for exchanging interfaces across compilation boundaries.

## Building the bootstrap compiler

The bootstrap compiler is written in C++23 and uses CMake and Ninja.

### Prerequisites

- A compiler with C++23 support.
- CMake 3.25 or newer and Ninja.
- vcpkg in **classic mode**, not manifest mode. Set `VCPKG_ROOT` to the vcpkg installation.
- LLVM development libraries, CLI11, nlohmann-json, and magic-enum.
- Catch2 3 and Python 3.11 or newer for the test suite.
- On Windows, the MSVC toolchain, Windows SDK, and LLD development libraries.

The CMake presets set `VCPKG_MANIFEST_MODE=OFF`. Install the dependencies into vcpkg using the triplet matching your build environment before configuring. Ensure LLVM and, on Windows, LLD are discoverable by CMake.

On Windows, run these commands from a Visual Studio Developer Command Prompt:

```bat
git clone https://github.com/kilnware-dev/Crucible.git
cd Crucible\bootstrap
cmake --preset release
cmake --build --preset release
```

The resulting compiler is located in `.build/release/bootstrap/` relative to the repository root (`crucible.exe` on Windows, `crucible` on Linux).

## Regression tests

Run the bootstrap's C++ and integration tests from `bootstrap/`:

```bat
ctest --preset release
```

The separate language regression suite checks successful compilation, expected diagnostics, and the behavior of compiled programs. From the repository root:

```bat
python tests/run.py --compiler .build/release/bootstrap/crucible.exe
```

Useful options:

- `--quick`: run reviewed smoke tests.
- `--suite 08_lifetime`: run a specific group.
- `--test <id>`: run an individual test.
- `--list`: list available tests.
- `-j 4`: control the number of concurrent tests.

On Linux, use the compiler executable without the `.exe` suffix.

## Building the standard library

From the repository root:

```bat
.\.build\release\bootstrap\crucible.exe --batch build cinnabar.yaml std
```

Crucible builds the required targets, including `clib` and the selected operating system's native library (`windows` or `linux`). The native libraries expose the platform ABI through the `win32` and `linux` namespaces, respectively; the standard library uses them rather than redeclaring operating-system interfaces. The CBI files and native libraries are produced in `.build/debug/` with the default profile. Keep the matching artifacts together.

## Your first Cinnabar project

Create a directory containing two files.

`main.cb`:

```cinnabar
include <std>;
import <std>;

fn main(i32 argc, char** argv) -> i32 {
    std::println(std::out, f"Hello, world!");
    return 0;
}
```

`cinnabar.yaml`:

```yaml
version: "2026.12"
default_target: hello

defaults:
  platform: host
  profile: debug

platforms:
  host:
    triple: host
    inherit-target-types: true
  windows:
    triple: x86_64-pc-windows-msvc
    types:
      - std::platform::Windows
  linux:
    triple: x86_64-unknown-linux-gnu
    types:
      - std::platform::Linux

targets:
  hello:
    type: executable
    entry: main.cb
    library-paths:
      - C:/path/to/Crucible/.build/debug
```

Replace the library path with the actual location of the compiled standard-library artifacts.

From your new project folder, run `crucible` (or use the full path to the executable), then enter these commands in the workspace terminal:

```text
build hello
run hello
```

The program should print `Hello, world!`. Enter `help` to discover more workspace commands.

For scripted builds and checks, use:

```text
crucible --batch build cinnabar.yaml hello
crucible --batch check cinnabar.yaml hello
```

## Repository structure

| Directory | Purpose |
| --- | --- |
| `bootstrap/` | C++ bootstrap compiler |
| `src/` | Compiler implementation written in Cinnabar |
| `libs/` | Standard library and native interfaces |
| `tests/` | Language and compiler regression tests |
| `examples/` | Example Cinnabar projects |

## Development status

Crucible is under active development. The bootstrap compiler is the current implementation; a self-hosted compiler written in Cinnabar is being developed alongside it.
