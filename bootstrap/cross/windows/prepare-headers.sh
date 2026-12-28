#!/usr/bin/env bash
# Prepare pinned architecture-independent C++ header packages.
set -euo pipefail

if [[ $# != 1 || -z "$1" ]]; then
    echo "Usage: $0 HEADER_WORK_DIRECTORY" >&2
    exit 2
fi
for tool in curl sha256sum dpkg-deb tar realpath awk find; do
    command -v "$tool" >/dev/null || { echo "Missing required tool: $tool" >&2; exit 1; }
done
mkdir -p -- "$1"
work=$(realpath -- "$1")
[[ "$work" != / && -O "$work" ]] || { echo "Use a caller-owned work directory, not /" >&2; exit 1; }
for path in cache prefix .prepared; do
    [[ ! -L "$work/$path" ]] || { echo "Refusing symbolic link: $work/$path" >&2; exit 1; }
done
mkdir -p -- "$work/cache"

# Pinned SHA256 from the signed Debian trixie Packages index at this snapshot.
base=https://snapshot.debian.org/archive/debian/20261221T000000Z
paths=(
    pool/main/c/cli11/libcli11-dev_2.4.1+ds-2_all.deb
    pool/main/m/magic-enum/libmagicenum-dev_0.9.7-1_all.deb
    pool/main/n/nlohmann-json3/nlohmann-json3-dev_3.11.3-2.1_all.deb
)
hashes=(
    3b44d5a1edc75b413b2dddfa81bcf7dac05dae8dae502e7d818d9c2b03392023
    832ab0dae68320f7010af0a295fe3065f687e051a74cf8d6f82ad8db4f5ea45b
    741a6a32f61a14eaf9560ba1814b27da8e78fa3b9bed9e8867ab46316ddf3793
)
check() {
    printf '%s  %s\n' "$1" "$2" | sha256sum --check --status
}
for i in "${!paths[@]}"; do
    file="$work/cache/${paths[$i]##*/}"
    [[ ! -L "$file" ]] || { echo "Refusing symbolic link: $file" >&2; exit 1; }
    if [[ ! -e "$file" ]]; then
        temp=$(mktemp "$work/cache/.download.XXXXXXXX")
        curl --fail --location --proto '=https' --proto-redir '=https' --retry 2 --output "$temp" "$base/${paths[$i]}"
        check "${hashes[$i]}" "$temp" || { echo "Downloaded hash mismatch: $file" >&2; exit 1; }
        mv --no-clobber -- "$temp" "$file"
    fi
    check "${hashes[$i]}" "$file" || { echo "Cached hash mismatch: $file" >&2; exit 1; }
    [[ "$(dpkg-deb -f "$file" Architecture)" == all ]] ||
        { echo "Expected an architecture-independent package: $file" >&2; exit 1; }
done

if [[ -f "$work/.prepared" ]]; then
    [[ -d "$work/prefix/usr/share/cmake/CLI11" &&
       -d "$work/prefix/usr/share/cmake/magic_enum" &&
       -d "$work/prefix/usr/share/cmake/nlohmann_json" ]] ||
        { echo "Incomplete prepared workspace; use a new work directory" >&2; exit 1; }
    echo "$work/prefix"
    exit 0
fi
[[ ! -e "$work/prefix" ]] ||
    { echo "Existing unmarked extraction; use a fresh work directory" >&2; exit 1; }
stage=$(mktemp -d "$work/.extract.XXXXXXXX")
for path in "${paths[@]}"; do
    file="$work/cache/${path##*/}"
    # Only verified official package contents; never execute maintainer scripts.
    dpkg-deb --fsys-tarfile "$file" | tar -tf - | awk '
        /^\// || /(^|\/)\.\.(\/|$)/ { bad=1 }
        END { exit bad }
    '
    dpkg-deb --fsys-tarfile "$file" | tar -xf - --no-same-owner --no-same-permissions -C "$stage"
done
if [[ -n "$(find "$stage" -type f \( -name '*.a' -o -name '*.so*' -o -name '*.dll' \) -print -quit)" ]]; then
    echo "Unexpected compiled library in the header-only prefix" >&2
    exit 1
fi
mv --no-clobber -- "$stage" "$work/prefix"
printf '%s\n' "Pinned Debian trixie header packages" > "$work/.prepared"
echo "$work/prefix"
