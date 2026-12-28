#!/usr/bin/env bash
# Build the Windows compiler from a caller-selected clean source revision.
set -euo pipefail

if [[ $# != 5 ]]; then
    echo "Usage: $0 SOURCE_COMMIT SOURCE_CHECKOUT PREPARED_CROSS_ROOT HEADER_PREFIX BUILD_DIRECTORY" >&2
    exit 2
fi
for tool in git realpath cmake ninja df awk grep find; do
    command -v "$tool" >/dev/null || { echo "Missing required host tool: $tool" >&2; exit 1; }
done

revision=$1
source_root=$(realpath -- "$2")
cross_root=$(realpath -- "$3")
headers=$(realpath -- "$4")
build_root=$(realpath -m -- "$5")
script_root=$(realpath -- "$(dirname -- "${BASH_SOURCE[0]}")")
toolchain="$script_root/toolchain.cmake"

[[ "$revision" =~ ^[0-9a-f]{40}$ &&
   "$(git -C "$source_root" rev-parse HEAD)" == "$revision" &&
   "$(git -C "$source_root" rev-parse --show-toplevel)" == "$source_root" &&
   -z "$(git -C "$source_root" status --porcelain)" ]] ||
    { echo "Use a clean source checkout at the exact requested commit" >&2; exit 1; }
[[ -f "$source_root/bootstrap/CMakeLists.txt" &&
   -f "$cross_root/.prepared" &&
   -f "$headers/usr/share/cmake/CLI11/CLI11Config.cmake" &&
   -f "$headers/usr/share/cmake/magic_enum/magic_enumConfig.cmake" &&
   -f "$headers/usr/share/cmake/nlohmann_json/nlohmann_jsonConfig.cmake" ]] ||
    { echo "Missing prepared source or toolchain inputs" >&2; exit 1; }

# Never create a build within a source/dependency tree, or reuse unrelated caches.
for root in "$source_root" "$cross_root" "$headers" "$script_root"; do
    case "$build_root/" in
        "$root/"*) echo "Build directory must be outside source and input trees" >&2; exit 1 ;;
    esac
    case "$root/" in
        "$build_root/"*) echo "Build directory must not contain source or input trees" >&2; exit 1 ;;
    esac
done
[[ "$build_root" != / && ! -L "$5" ]] || { echo "Unsafe build directory" >&2; exit 1; }
mkdir -p -- "$build_root"
[[ -O "$build_root" ]] || { echo "Build directory must belong to caller" >&2; exit 1; }
if [[ -f "$build_root/CMakeCache.txt" ]]; then
    grep -Fxq "CMAKE_HOME_DIRECTORY:INTERNAL=$source_root/bootstrap" "$build_root/CMakeCache.txt" &&
    grep -Fxq "CMAKE_TOOLCHAIN_FILE:FILEPATH=$toolchain" "$build_root/CMakeCache.txt" ||
        { echo "Build cache belongs to another configuration" >&2; exit 1; }
elif [[ -n "$(find "$build_root" -mindepth 1 -maxdepth 1 -print -quit)" ]]; then
    echo "Use an empty build directory or matching CMake cache" >&2
    exit 1
fi

available=$(df -Pk -- "$build_root" | awk 'END { print $4 }')
[[ "$available" -ge 2097152 ]] || { echo "Need at least 2 GiB free for compiler build" >&2; exit 1; }
jobs=${CRUCIBLE_BUILD_JOBS:-2}
[[ "$jobs" == 1 || "$jobs" == 2 ]] || { echo "CRUCIBLE_BUILD_JOBS must be 1 or 2" >&2; exit 1; }
if [[ -r /proc/meminfo ]]; then
    mem=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo)
    if [[ "$mem" -lt 1572864 ]]; then
        echo "Need at least 1.5 GiB available memory before compiling" >&2
        exit 1
    elif [[ "$mem" -lt 3145728 ]]; then
        jobs=1
    fi
fi

# Host CMake/Ninja only; avoid importing host LLVM, flags or package paths.
unset CMAKE_PREFIX_PATH LD_LIBRARY_PATH CC CXX CFLAGS CXXFLAGS CPPFLAGS LDFLAGS PKG_CONFIG_PATH PKG_CONFIG_LIBDIR
cmake -S "$source_root/bootstrap" -B "$build_root" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG' \
    -DBUILD_TESTING=OFF -DCRUCIBLE_ENABLE_ASAN=OFF \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
    -DCRUCIBLE_WINDOWS_CROSS_ROOT="$cross_root" \
    -DCLI11_DIR="$headers/usr/share/cmake/CLI11" \
    -Dmagic_enum_DIR="$headers/usr/share/cmake/magic_enum" \
    -Dnlohmann_json_DIR="$headers/usr/share/cmake/nlohmann_json"
cmake --build "$build_root" --target Crucible --parallel "$jobs"
echo "Source: $revision"
echo "Compiler: $build_root/crucible.exe"
