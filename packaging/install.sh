#!/bin/sh
# Installs AXON below ~/.axon, or updates it:
#
#     curl -fsSL https://raw.githubusercontent.com/theaxonproject/language/main/packaging/install.sh | sh
#
# AXON_DIR names another directory, AXUP_SERVER another server for downloads,
# and the first argument another version: `sh install.sh 2.0.0`.
set -eu

name="${1:-stable}"
server="${AXUP_SERVER:-https://github.com/theaxonproject/language/releases}"

fail() {
    echo "install.sh: $1" >&2
    exit 1
}

fetch() {
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL "$1" -o "$2"
    elif command -v wget >/dev/null 2>&1; then
        wget -q "$1" -O "$2"
    else
        fail "curl or wget is needed"
    fi || fail "cannot download $1"
}

case "$(uname -m)" in
    x86_64 | amd64) arch=x86_64 ;;
    aarch64 | arm64) arch=aarch64 ;;
    *) fail "there is no AXON for $(uname -m) processors; it can be built with make" ;;
esac
case "$(uname -s)" in
    Darwin) system=apple-darwin ;;
    Linux)
        # musl's loader says so when it is asked for its version
        if ldd --version 2>&1 | grep -qi musl; then system=unknown-linux-musl; else system=unknown-linux-gnu; fi
        ;;
    *) fail "there is no AXON for $(uname -s)" ;;
esac
target="$arch-$system"

case "$name" in
    stable) url="$server/latest/download" ;;
    nightly) url="$server/download/nightly" ;;
    *) url="$server/download/v${name#v}" ;;
esac

dir="$(mktemp -d)"
trap 'rm -rf "$dir"' EXIT
fetch "$url/SHA256SUMS" "$dir/SHA256SUMS"
line="$(grep -- "-$target.tar.gz\$" "$dir/SHA256SUMS" | head -n 1)" || true
[ -n "$line" ] || fail "the release $name has nothing for $target"
sum="${line%% *}"
file="${line##*[ *]}"

echo "downloading $file"
fetch "$url/$file" "$dir/$file"
if command -v sha256sum >/dev/null 2>&1; then
    found="$(sha256sum "$dir/$file")"
else
    found="$(shasum -a 256 "$dir/$file")"
fi
[ "${found%% *}" = "$sum" ] || fail "$file is damaged: its checksum is not the one in SHA256SUMS"

mkdir "$dir/axon"
tar -xzf "$dir/$file" -C "$dir/axon"
"$dir"/axon/*/bin/axon axup install "$name" --from "$dir/$file"
