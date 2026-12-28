#!/usr/bin/env bash
# Prepare pinned Linux-to-Windows x64 cross-build inputs, without installation.
set -euo pipefail

if [[ $# != 1 || -z "$1" ]]; then
    echo "Usage: $0 WORK_DIRECTORY" >&2
    exit 2
fi
for tool in curl sha256sum tar xz zstd realpath df awk; do
    command -v "$tool" >/dev/null || { echo "Missing required tool: $tool" >&2; exit 1; }
done
mkdir -p -- "$1"
work=$(realpath -- "$1")
[[ "$work" != / && -O "$work" ]] || { echo "Use a caller-owned work directory, not /" >&2; exit 1; }
for path in cache toolchain msys .prepared; do
    [[ ! -L "$work/$path" ]] || { echo "Refusing symbolic link: $work/$path" >&2; exit 1; }
done

# Require space for compressed inputs, extracted packages and a smoke link.
available=$(df -Pk -- "$work" | awk 'END { print $4 }')
if [[ ! -f "$work/.prepared" && "$available" -lt 7340032 ]]; then
    echo "Need at least 7 GiB free in the work filesystem" >&2
    exit 1
fi

mkdir -p -- "$work/cache"
cache="$work/cache"
base=https://repo.msys2.org/mingw/clang64
mingw=llvm-mingw-20260616-ucrt-ubuntu-22.04-x86_64.tar.xz
packages=(
    mingw-w64-clang-x86_64-llvm22-22.1.8-4-any.pkg.tar.zst
    mingw-w64-clang-x86_64-lld22-22.1.8-4-any.pkg.tar.zst
    mingw-w64-clang-x86_64-libc++22-22.1.8-3-any.pkg.tar.zst
    mingw-w64-clang-x86_64-libunwind22-22.1.8-3-any.pkg.tar.zst
    mingw-w64-clang-x86_64-zlib-1.4-3-any.pkg.tar.zst
    mingw-w64-clang-x86_64-zstd-1.6.0-1-any.pkg.tar.zst
)
hashes=(
    c3523555a7c5658438ceda8e722d150cf97433bd2d4b6ae38bc31fddb47af450
    c6414d7052e011283adbd03dfb0e94f50c65b76d9d39708ae11799d285b08a97
    fedf63b19c804e631d8ffea4b64dd09b0c91b0fedf69078730ba567a95b24e85
    8db5e66f014caec07edfe6af3e20813c53661c15b5377c7ebb2650201725cff9
    7aa94952f051c8fc18af1d0eb893f29935fba83fc9f1a5dc7714e77ad64dac0d
    2b277df2602e6e862800c261b0bc7fd479b00cc51e20bb2123191536ab10605e
)
mingw_hash=534b92e067b22a6b4441f48ae9240a3341b17825d04d577eab0cf85c44b4deda
check() {
    printf '%s  %s\n' "$1" "$2" | sha256sum --check --status
}
fetch() {
    local url=$1 hash=$2 file=$3 temp
    [[ ! -L "$cache/$file" ]] || { echo "Refusing symbolic link: $cache/$file" >&2; exit 1; }
    if [[ -e "$cache/$file" ]]; then
        check "$hash" "$cache/$file" || { echo "Cached hash mismatch: $file" >&2; exit 1; }
        return
    fi
    temp=$(mktemp "$cache/.download.XXXXXXXX")
    curl --fail --location --proto '=https' --proto-redir '=https' --retry 2 --output "$temp" "$url"
    check "$hash" "$temp" || { echo "Downloaded hash mismatch: $file" >&2; exit 1; }
    mv --no-clobber -- "$temp" "$cache/$file"
    check "$hash" "$cache/$file"
}

fetch "https://github.com/mstorsjo/llvm-mingw/releases/download/20260616/$mingw" "$mingw_hash" "$mingw"
for i in "${!packages[@]}"; do
    fetch "$base/${packages[$i]}" "${hashes[$i]}" "${packages[$i]}"
done

if [[ -f "$work/.prepared" ]]; then
    [[ -x "$work/toolchain/bin/x86_64-w64-mingw32-clang++" &&
       -f "$work/msys/clang64/opt/llvm22/lib/cmake/llvm/LLVMConfig.cmake" ]] ||
        { echo "Incomplete prepared workspace; use a new work directory" >&2; exit 1; }
    echo "Inputs already prepared: $work"
    exit 0
fi
[[ ! -e "$work/toolchain" && ! -e "$work/msys" ]] ||
    { echo "Existing unmarked extraction; use a fresh work directory" >&2; exit 1; }

# Only hash-pinned archives from the listed official releases are extracted.
# GNU tar rejects unsafe traversal; additionally reject absolute and .. members.
safe_members() {
    tar -tf "$1" | awk '
        /^\// || /(^|\/)\.\.(\/|$)/ { bad=1 }
        END { exit bad }
    '
}
stage=$(mktemp -d "$work/.extract.XXXXXXXX")
mkdir "$stage/toolchain" "$stage/msys"
safe_members "$cache/$mingw"
tar -xf "$cache/$mingw" --no-same-owner --no-same-permissions --strip-components=1 -C "$stage/toolchain"
for file in "${packages[@]}"; do
    safe_members "$cache/$file"
    # Select only the target prefix, excluding package-manager metadata.
    tar -xf "$cache/$file" --no-same-owner --no-same-permissions -C "$stage/msys" clang64
done
[[ -x "$stage/toolchain/bin/x86_64-w64-mingw32-clang++" &&
   -f "$stage/msys/clang64/opt/llvm22/lib/cmake/llvm/LLVMConfig.cmake" ]] ||
    { echo "Unexpected archive layout" >&2; exit 1; }
mv --no-clobber -- "$stage/toolchain" "$work/toolchain"
mv --no-clobber -- "$stage/msys" "$work/msys"
rmdir "$stage"
printf '%s\n' "llvm-mingw 20260616 / clang64 LLVM 22.1.8" > "$work/.prepared"
echo "Prepared pinned cross-build inputs: $work"
